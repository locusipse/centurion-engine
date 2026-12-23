// @file run.t.cpp
// @brief Unit tests for `etcli.run` — handlers, `dispatch` and `run`.
//
// One tree and one pair of in-memory writers serve every case, so a whole run
// is observed as the three things a program's caller sees: the exit code, what
// went to stdout and what went to stderr. The writers are fixed arrays, not
// strings, so the same run is checked in a `static_assert` (the handlers are
// `constexpr`) and under the allocation guard. The one test that needs a
// growable buffer, a token longer than any fixed one, says so.
#include <catch2/catch_test_macros.hpp>

import std;
import etcli;
import etcli.run;

namespace etcli_test {
extern bool allocation_forbidden;
} // namespace etcli_test

namespace {

// Pre-order indices: 0 tool, 1 copy, 2 remote, 3 remote add, 4 ping.
// Root options: 0 --verbose (count), 1 --profile, 2 --tag (append), 3 --old
// (deprecated, negatable, alias --ancient, short -o), 4 --older (deprecated).
// copy options: 0 --force, 1 --stale (deprecated), 2 --retries; positionals 0
// source, 1 dest. `remote` and `ping` have no handler.
constexpr auto tree = etcli::cmd({
    .name_        = "tool",
    .summary_     = "Run fixture",
    .options_     = etcli::options(etcli::opt({.long_name_  = "--verbose",
                                               .short_name_ = 'v',
                                               .value_      = etcli::value_kind::boolean,
                                               .action_     = etcli::option_action::count}),
                                   etcli::opt({.long_name_     = "--profile",
                                               .value_         = etcli::value_kind::text,
                                               .action_        = etcli::option_action::set,
                                               .default_value_ = "dev"}),
                                   etcli::opt({.long_name_  = "--tag",
                                               .short_name_ = 't',
                                               .value_      = etcli::value_kind::text,
                                               .action_     = etcli::option_action::append}),
                                   etcli::opt({.long_name_  = "--old",
                                               .short_name_ = 'o',
                                               .visibility_ = etcli::visibility::deprecated,
                                               .negatable_  = true,
                                               .aliases_    = etcli::option_aliases("--ancient")}),
                                   etcli::opt({.long_name_ = "--older", .visibility_ = etcli::visibility::deprecated})),
    .subcommands_ = etcli::subcommands(
        etcli::cmd({
            .name_        = "copy",
            .summary_     = "Copy files",
            .aliases_     = etcli::command_aliases("cp"),
            .options_     = etcli::options(etcli::opt({.long_name_ = "--force", .short_name_ = 'f'}),
                                           etcli::opt({.long_name_ = "--stale", .visibility_ = etcli::visibility::deprecated}),
                                           etcli::opt({.long_name_     = "--retries",
                                                       .value_         = etcli::value_kind::signed_integer,
                                                       .action_        = etcli::option_action::set,
                                                       .default_value_ = "3"})),
            .positionals_ = etcli::positionals(etcli::pos({.name_ = "source", .value_ = etcli::value_kind::text}),
                                               etcli::pos({.name_ = "dest", .value_ = etcli::value_kind::text})),
        }),
        etcli::cmd({
            .name_        = "remote",
            .summary_     = "Manage remotes",
            .subcommands_ = etcli::subcommands(etcli::cmd({
                .name_        = "add",
                .summary_     = "Add a remote",
                .options_     = etcli::options(etcli::opt({.long_name_ = "--fetch", .short_name_ = 'F'})),
                .positionals_ = etcli::positionals(etcli::pos({.name_ = "name", .value_ = etcli::value_kind::text}),
                                                   etcli::pos({.name_ = "url", .value_ = etcli::value_kind::text})),
            })),
        }),
        etcli::cmd({.name_ = "ping", .summary_ = "Check the link"})),
});

static_assert(etcli::valid(tree));

constexpr std::size_t root_index   = 0;
constexpr std::size_t copy_index   = 1;
constexpr std::size_t remote_index = 2;
constexpr std::size_t add_index    = 3;
constexpr std::size_t ping_index   = 4;

// A writer over a fixed array: constant-evaluable, allocation-free, and it
// counts the flushes the runner asks for.
template <std::size_t Capacity>
struct memory_writer {
  std::array<char, Capacity> buffer_{};
  std::size_t                size_{};
  std::size_t                flushes_{};
  std::size_t                writes_{};

  constexpr auto operator()(std::string_view text) -> bool {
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
    return true;
  }

  [[nodiscard]] constexpr auto view() const -> std::string_view {
    return {buffer_.data(), size_};
  }
};

using page_writer = memory_writer<4096>;

// Help of one command as the core renders it, plain or coloured.
auto help_text(std::size_t command, bool color = false) -> std::string {
  std::array<char, 4096> buffer{};
  etcli::text_sink       sink{buffer};
  etcli::render_help(tree, command, sink, etcli::render_options{.color_ = color});
  return std::string{sink.view()};
}

// What a handler saw, filled in by the handlers below.
struct calls {
  std::size_t   copy_{};
  std::size_t   add_{};
  bool          force_{};
  std::string   source_{};
  std::string   dest_{};
  std::string   profile_{};
  std::size_t   tags_{};
  std::uint64_t verbose_{};
  std::int64_t  retries_{};
  std::size_t   err_size_at_call_{};
};

} // namespace

TEST_CASE("run calls the matched handler once with its typed results and writes nothing else", "[run][handler]") {
  calls       seen{};
  page_writer out{};
  page_writer err{};

  auto const copy = [&](etcli::invocation<tree, copy_index> const& call) -> etcli::handler_result {
    ++seen.copy_;
    auto const& own = call.result();
    seen.force_     = std::get<0>(own);
    seen.retries_   = std::get<2>(own);
    seen.source_    = std::string{std::get<3>(own)};
    seen.dest_      = std::string{std::get<4>(own)};
    // The root's options are the ones `copy` inherits: `result<0>()` is the root's own result.
    auto const& inherited = call.template result<root_index>();
    seen.verbose_         = std::get<0>(inherited);
    seen.profile_         = std::string{std::get<1>(inherited)};
    seen.tags_            = std::get<2>(inherited).size();
    REQUIRE(call.state().command_index() == copy_index);
    return {};
  };
  auto const add = [&](etcli::invocation<tree, add_index> const&) -> etcli::handler_result {
    ++seen.add_;
    return {};
  };
  auto const table = etcli::handlers<tree>(etcli::on<"copy">(copy), etcli::on<"remote add">(add));

  std::array<std::string_view, 10> const full{"-vv", "--profile", "prod", "-t", "a", "-t", "b", "copy", "x", "y"};
  auto const                             code = etcli::run(tree, table, etcli::borrowed_arguments::from_arguments(full),
                                                           etcli::run_options{.stdout_ = out, .stderr_ = err});

  REQUIRE(code == 0);
  REQUIRE(seen.copy_ == 1);
  REQUIRE(seen.add_ == 0);
  REQUIRE_FALSE(seen.force_);
  REQUIRE(seen.retries_ == 3);
  REQUIRE(seen.source_ == "x");
  REQUIRE(seen.dest_ == "y");
  REQUIRE(seen.verbose_ == 2);
  REQUIRE(seen.profile_ == "prod");
  REQUIRE(seen.tags_ == 2);
  REQUIRE(out.view().empty());
  REQUIRE(err.view().empty());
}

TEST_CASE("a nested command's handler is named by its path and an alias selects it", "[run][handler]") {
  calls       seen{};
  page_writer out{};
  page_writer err{};
  auto const  add = [&](etcli::invocation<tree, add_index> const& call) -> etcli::handler_result {
    ++seen.add_;
    seen.source_ = std::string{std::get<2>(call.result())};
    return {};
  };
  auto const copy = [&](etcli::invocation<tree, copy_index> const&) -> etcli::handler_result {
    ++seen.copy_;
    return {};
  };
  auto const table = etcli::handlers<tree>(etcli::on<"remote add">(add), etcli::on<"copy">(copy));

  std::array<std::string_view, 4> const nested{"remote", "add", "origin", "git://host"};
  REQUIRE(etcli::run(tree, table, etcli::borrowed_arguments::from_arguments(nested),
                     etcli::run_options{.stdout_ = out, .stderr_ = err}) == 0);
  REQUIRE(seen.add_ == 1);
  REQUIRE(seen.source_ == "git://host");

  std::array<std::string_view, 3> const alias{"cp", "a", "b"};
  REQUIRE(etcli::run(tree, table, etcli::borrowed_arguments::from_arguments(alias),
                     etcli::run_options{.stdout_ = out, .stderr_ = err}) == 0);
  REQUIRE(seen.copy_ == 1);
}

TEST_CASE("the root is named by the empty path", "[run][handler]") {
  std::size_t count = 0;
  auto const  root  = [&](etcli::invocation<tree, root_index> const& call) -> etcli::handler_result {
    ++count;
    REQUIRE(std::get<1>(call.result()) == "dev");
    return {};
  };
  auto const                            table = etcli::handlers<tree>(etcli::on<"">(root));
  page_writer                           out{};
  page_writer                           err{};
  std::array<std::string_view, 1> const tokens{"-v"};
  REQUIRE(etcli::run(tree, table, etcli::borrowed_arguments::from_arguments(tokens),
                     etcli::run_options{.stdout_ = out, .stderr_ = err}) == 0);
  REQUIRE(count == 1);
}

TEST_CASE("help and a matched command without a handler write that command's help to stdout", "[run][help]") {
  auto const table = etcli::handlers<tree>();

  auto const check = [&table](std::initializer_list<std::string_view> arguments, std::size_t command) {
    page_writer out{};
    page_writer err{};
    auto const  tokens = std::vector<std::string_view>{arguments};
    auto const  code   = etcli::run(tree, table, etcli::borrowed_arguments::from_arguments(tokens),
                                    etcli::run_options{.stdout_ = out, .stderr_ = err});
    REQUIRE(code == 0);
    REQUIRE(out.view() == help_text(command));
    REQUIRE(err.view().empty());
    // One write for the page, then stdout is flushed.
    REQUIRE(out.writes_ == 1);
    REQUIRE(out.flushes_ >= 1);
  };

  check({"--help"}, root_index);
  check({"-h"}, root_index);
  check({"copy", "-h"}, copy_index);
  check({"remote", "add", "--help"}, add_index);
  // No arguments at all: the root has no handler, so its help.
  check({}, root_index);
  // A command that matched and has no handler: help, not an error.
  check({"ping"}, ping_index);
  check({"remote"}, remote_index);
}

TEST_CASE("a parse error is one line on stderr, nothing on stdout, and the usage code", "[run][error]") {
  auto const                            table = etcli::handlers<tree>();
  page_writer                           out{};
  page_writer                           err{};
  std::array<std::string_view, 1> const tokens{"--bogus"};
  auto const                            code = etcli::run(tree, table, etcli::borrowed_arguments::from_arguments(tokens),
                                                          etcli::run_options{.stdout_ = out, .stderr_ = err});
  REQUIRE(code == 2);
  REQUIRE(err.view() == "error: unrecognized option '--bogus'\n");
  REQUIRE(out.view().empty());
  REQUIRE(err.flushes_ >= 1);

  page_writer                           out_two{};
  page_writer                           err_two{};
  std::array<std::string_view, 2> const missing{"copy", "a"};
  REQUIRE(etcli::run(tree, table, etcli::borrowed_arguments::from_arguments(missing),
                     etcli::run_options{.stdout_ = out_two, .stderr_ = err_two}) == 2);
  REQUIRE(err_two.view() == "error: missing required argument <dest>\n");
}

TEST_CASE("an offending token of any length is written whole", "[run][error]") {
  // The one test that needs a buffer no fixed size could hold.
  struct growable {
    std::string text_{};
    auto        operator()(std::string_view text) -> bool {
      text_ += text;
      return true;
    }
  };
  auto const table = etcli::handlers<tree>();
  for (std::size_t length :
       {std::size_t{1}, std::size_t{200}, std::size_t{255}, std::size_t{256}, std::size_t{257}, std::size_t{5000}}) {
    auto const                            token = "--" + std::string(length, 'x');
    growable                              out{};
    growable                              err{};
    std::array<std::string_view, 1> const tokens{token};
    auto const                            code = etcli::run(tree, table, etcli::borrowed_arguments::from_arguments(tokens),
                                                            etcli::run_options{.stdout_ = out, .stderr_ = err});
    REQUIRE(code == 2);
    REQUIRE(err.text_ == "error: unrecognized option '" + token + "'\n");
    REQUIRE(out.text_.empty());
  }
}

TEST_CASE("a handler failure is written as error: name, with its message when it has one", "[run][failure]") {
  auto const fails = [](etcli::invocation<tree, copy_index> const&) -> etcli::handler_result {
    return std::unexpected(etcli::handler_failure{.name_ = "no_such_file"});
  };
  auto const fails_with = [](etcli::invocation<tree, add_index> const&) -> etcli::handler_result {
    return std::unexpected(etcli::handler_failure{.name_ = "unreachable", .message_ = "host does not answer"});
  };
  auto const table = etcli::handlers<tree>(etcli::on<"copy">(fails), etcli::on<"remote add">(fails_with));

  page_writer                           out{};
  page_writer                           err{};
  std::array<std::string_view, 3> const copy_tokens{"copy", "a", "b"};
  REQUIRE(etcli::run(tree, table, etcli::borrowed_arguments::from_arguments(copy_tokens),
                     etcli::run_options{.stdout_ = out, .stderr_ = err}) == 1);
  REQUIRE(err.view() == "error: no_such_file\n");
  REQUIRE(out.view().empty());
  REQUIRE(err.flushes_ >= 1);

  page_writer                           out_two{};
  page_writer                           err_two{};
  std::array<std::string_view, 4> const add_tokens{"remote", "add", "o", "u"};
  REQUIRE(etcli::run(tree, table, etcli::borrowed_arguments::from_arguments(add_tokens),
                     etcli::run_options{.stdout_ = out_two, .stderr_ = err_two}) == 1);
  REQUIRE(err_two.view() == "error: unreachable: host does not answer\n");
}

TEST_CASE("the failure hook gives the exit code, and the configured codes apply", "[run][failure]") {
  auto const fails = [](etcli::invocation<tree, copy_index> const&) -> etcli::handler_result {
    return std::unexpected(etcli::handler_failure{.name_ = "boom"});
  };
  auto const                            table = etcli::handlers<tree>(etcli::on<"copy">(fails));
  std::array<std::string_view, 3> const tokens{"copy", "a", "b"};
  auto const                            arguments = etcli::borrowed_arguments::from_arguments(tokens);

  // A hook that handles the failure itself: the runner writes no line of its own.
  std::string seen_name{};
  auto const  handles = [&seen_name](etcli::handler_failure const& failure, etcli::writer const& err) -> std::optional<int> {
    seen_name = std::string{failure.name_};
    static_cast<void>(err("custom: "));
    static_cast<void>(err(failure.name_));
    static_cast<void>(err("\n"));
    return 7;
  };
  page_writer out{};
  page_writer err{};
  REQUIRE(etcli::run(tree, table, arguments,
                     etcli::run_options{.stdout_ = out, .stderr_ = err, .on_handler_failure_ = handles}) == 7);
  REQUIRE(seen_name == "boom");
  REQUIRE(err.view() == "custom: boom\n");

  // A hook with no opinion: the configured handler code, and still no default line.
  auto const  declines = [](etcli::handler_failure const&, etcli::writer const&) -> std::optional<int> { return std::nullopt; };
  page_writer out_two{};
  page_writer err_two{};
  REQUIRE(etcli::run(tree, table, arguments,
                     etcli::run_options{.stdout_             = out_two,
                                        .stderr_             = err_two,
                                        .exit_codes_         = {.success_ = 0, .parse_error_ = 64, .handler_error_ = 70},
                                        .on_handler_failure_ = declines}) == 70);
  REQUIRE(err_two.view().empty());

  // The codes are configurable for every outcome.
  page_writer                           out_three{};
  page_writer                           err_three{};
  std::array<std::string_view, 1> const bad{"--bogus"};
  REQUIRE(etcli::run(tree, table, etcli::borrowed_arguments::from_arguments(bad),
                     etcli::run_options{.stdout_     = out_three,
                                        .stderr_     = err_three,
                                        .exit_codes_ = {.success_ = 10, .parse_error_ = 64, .handler_error_ = 70}}) == 64);
  std::array<std::string_view, 1> const help{"--help"};
  REQUIRE(etcli::run(tree, table, etcli::borrowed_arguments::from_arguments(help),
                     etcli::run_options{.stdout_     = out_three,
                                        .stderr_     = err_three,
                                        .exit_codes_ = {.success_ = 10, .parse_error_ = 64, .handler_error_ = 70}}) == 10);
}

TEST_CASE("a handler that succeeds flushes stdout and returns the success code", "[run][handler]") {
  auto const  ok    = [](etcli::invocation<tree, copy_index> const&) -> etcli::handler_result { return {}; };
  auto const  table = etcli::handlers<tree>(etcli::on<"copy">(ok));
  page_writer out{};
  page_writer err{};
  std::array<std::string_view, 3> const tokens{"copy", "a", "b"};
  REQUIRE(etcli::run(tree, table, etcli::borrowed_arguments::from_arguments(tokens),
                     etcli::run_options{.stdout_ = out, .stderr_ = err, .exit_codes_ = {.success_ = 3}}) == 3);
  REQUIRE(out.flushes_ == 1);
}

TEST_CASE("a value that does not convert is a usage error that names the option", "[run][error]") {
  std::size_t count = 0;
  auto const  copy  = [&count](etcli::invocation<tree, copy_index> const&) -> etcli::handler_result {
    ++count;
    return {};
  };
  auto const                            table = etcli::handlers<tree>(etcli::on<"copy">(copy));
  page_writer                           out{};
  page_writer                           err{};
  std::array<std::string_view, 5> const tokens{"copy", "--retries", "many", "a", "b"};
  REQUIRE(etcli::run(tree, table, etcli::borrowed_arguments::from_arguments(tokens),
                     etcli::run_options{.stdout_ = out, .stderr_ = err}) == 2);
  REQUIRE(count == 0);
  REQUIRE(err.view() == "error: invalid value for '--retries'\n");
  REQUIRE(out.view().empty());
}

namespace {

// Run a one-token command line against a table with no handlers and return what
// reached each stream.
struct streams {
  int         code_{};
  page_writer out_{};
  page_writer err_{};
};

auto run_one(std::string_view token, std::string_view version, std::string_view about = {}) -> streams {
  streams                               result{};
  auto const                            table = etcli::handlers<tree>();
  std::array<std::string_view, 1> const tokens{token};
  result.code_ =
      etcli::run(tree, table, etcli::borrowed_arguments::from_arguments(tokens),
                 etcli::run_options{.stdout_ = result.out_, .stderr_ = result.err_, .version_ = version, .about_ = about});
  return result;
}

} // namespace

TEST_CASE("the version flag and the word version, as the only argument, write the version and succeed", "[run][version]") {
  for (std::string_view word : {"--version", "version"}) {
    auto const result = run_one(word, "tool 1.2.3");
    REQUIRE(result.code_ == 0);
    REQUIRE(result.out_.view() == "tool 1.2.3\n");
    REQUIRE(result.err_.view().empty());
  }
}

TEST_CASE("the version flag is parsed normally when it is not alone or no version is set", "[run][version]") {
  auto const table = etcli::handlers<tree>();

  // `-v --version`: two tokens, so the built-in does not apply and the parse
  // sees an unknown option.
  page_writer                           out{};
  page_writer                           err{};
  std::array<std::string_view, 2> const two{"-v", "--version"};
  REQUIRE(etcli::run(tree, table, etcli::borrowed_arguments::from_arguments(two),
                     etcli::run_options{.stdout_ = out, .stderr_ = err, .version_ = "tool 1.2.3"}) == 2);
  REQUIRE(err.view() == "error: unrecognized option '--version'\n");

  // No version set: `--version` is an unknown option, and `version` an unknown command.
  auto const unset = run_one("--version", {});
  REQUIRE(unset.code_ == 2);
  REQUIRE(unset.err_.view() == "error: unrecognized option '--version'\n");
  auto const word = run_one("version", {});
  REQUIRE(word.code_ == 2);
  REQUIRE(word.err_.view() == "error: unrecognized command 'version'\n");
}

TEST_CASE("a root command named version wins over the word", "[run][version]") {
  static constexpr auto with_version = etcli::cmd({
      .name_    = "tool",
      .summary_ = "Has a version command",
      .subcommands_ =
          etcli::subcommands(etcli::cmd({.name_ = "version", .summary_ = "Show it"}),
                             etcli::cmd({.name_ = "about", .summary_ = "Say it", .aliases_ = etcli::command_aliases("info")})),
  });
  static_assert(etcli::valid(with_version));
  std::size_t count = 0;
  auto const  show  = [&count](etcli::invocation<with_version, 1> const&) -> etcli::handler_result {
    ++count;
    return {};
  };
  auto const                            table = etcli::handlers<with_version>(etcli::on<"version">(show));
  page_writer                           out{};
  page_writer                           err{};
  std::array<std::string_view, 1> const word{"version"};
  REQUIRE(etcli::run(with_version, table, etcli::borrowed_arguments::from_arguments(word),
                     etcli::run_options{.stdout_ = out, .stderr_ = err, .version_ = "tool 1.2.3"}) == 0);
  REQUIRE(count == 1);
  REQUIRE(out.view().empty());

  // `--version` is not a command, so it is still answered.
  std::array<std::string_view, 1> const flag{"--version"};
  REQUIRE(etcli::run(with_version, table, etcli::borrowed_arguments::from_arguments(flag),
                     etcli::run_options{.stdout_ = out, .stderr_ = err, .version_ = "tool 1.2.3"}) == 0);
  REQUIRE(out.view() == "tool 1.2.3\n");

  // A command's alias counts as the root having that command: `about` is a command here.
  page_writer                           out_two{};
  page_writer                           err_two{};
  std::array<std::string_view, 1> const alias_word{"about"};
  REQUIRE(etcli::run(with_version, table, etcli::borrowed_arguments::from_arguments(alias_word),
                     etcli::run_options{.stdout_ = out_two, .stderr_ = err_two, .version_ = "tool 1.2.3"}) == 0);
  REQUIRE(out_two.view().find("Say it") != std::string_view::npos);
}

TEST_CASE("the about flag writes the about text, falling back to the root name and version", "[run][version]") {
  for (std::string_view word : {"--about", "about"}) {
    auto const text = run_one(word, "1.2.3", "A tool that does things");
    REQUIRE(text.code_ == 0);
    REQUIRE(text.out_.view() == "A tool that does things\n");

    auto const fallback = run_one(word, "1.2.3");
    REQUIRE(fallback.code_ == 0);
    REQUIRE(fallback.out_.view() == "tool 1.2.3\n");
  }
  // With neither set the token is parsed normally.
  auto const neither = run_one("--about", {});
  REQUIRE(neither.code_ == 2);
  REQUIRE(neither.err_.view() == "error: unrecognized option '--about'\n");
  // About text without a version still answers.
  auto const only_about = run_one("about", {}, "Just this");
  REQUIRE(only_about.code_ == 0);
  REQUIRE(only_about.out_.view() == "Just this\n");
}

namespace {

// Run `tool --help` with a colour policy and report whether the help came
// coloured.
struct colour_case {
  etcli::color_mode               mode_{etcli::color_mode::automatic};
  bool                            terminal_{false};
  std::optional<std::string_view> no_color_{};
  bool                            has_lookup_{true};
};

auto coloured(colour_case const& policy) -> bool {
  auto const table  = etcli::handlers<tree>();
  auto const lookup = [&policy](std::string_view name) -> std::optional<std::string_view> {
    return name == "NO_COLOR" ? policy.no_color_ : std::nullopt;
  };
  page_writer                           out{};
  page_writer                           err{};
  std::array<std::string_view, 1> const tokens{"--help"};
  auto                                  options =
      etcli::run_options{.stdout_ = out, .stderr_ = err, .color_ = policy.mode_, .stdout_is_terminal_ = policy.terminal_};
  if (policy.has_lookup_) {
    options.environment_ = lookup;
  }
  REQUIRE(etcli::run(tree, table, etcli::borrowed_arguments::from_arguments(tokens), options) == 0);
  REQUIRE(err.view().empty());
  auto const has_escape = out.view().find('\x1b') != std::string_view::npos;
  REQUIRE(out.view() == help_text(root_index, has_escape));
  return has_escape;
}

} // namespace

TEST_CASE("always and never apply as named", "[run][color]") {
  using enum etcli::color_mode;
  REQUIRE(coloured({.mode_ = always}));
  REQUIRE(coloured({.mode_ = always, .terminal_ = false, .no_color_ = "1"}));
  REQUIRE_FALSE(coloured({.mode_ = never, .terminal_ = true}));
}

TEST_CASE("automatic colours only for a terminal with NO_COLOR unset", "[run][color]") {
  REQUIRE(coloured({.terminal_ = true}));
  REQUIRE_FALSE(coloured({.terminal_ = false}));
  // Any value of NO_COLOR turns colour off, the empty one included.
  REQUIRE_FALSE(coloured({.terminal_ = true, .no_color_ = std::string_view{"1"}}));
  REQUIRE_FALSE(coloured({.terminal_ = true, .no_color_ = std::string_view{""}}));
  // Without a lookup, NO_COLOR is not seen.
  REQUIRE(coloured({.terminal_ = true, .has_lookup_ = false}));
}

TEST_CASE("colour reaches help only: errors and warnings are plain", "[run][color]") {
  auto const  ok    = [](etcli::invocation<tree, copy_index> const&) -> etcli::handler_result { return {}; };
  auto const  table = etcli::handlers<tree>(etcli::on<"copy">(ok));
  page_writer out{};
  page_writer err{};
  std::array<std::string_view, 4> const warned{"-o", "copy", "a", "b"};
  REQUIRE(etcli::run(tree, table, etcli::borrowed_arguments::from_arguments(warned),
                     etcli::run_options{.stdout_ = out, .stderr_ = err, .color_ = etcli::color_mode::always}) == 0);
  REQUIRE(err.view() == "warning: '--old' is deprecated\n");

  page_writer                           out_two{};
  page_writer                           err_two{};
  std::array<std::string_view, 1> const bad{"--bogus"};
  REQUIRE(etcli::run(tree, table, etcli::borrowed_arguments::from_arguments(bad),
                     etcli::run_options{.stdout_ = out_two, .stderr_ = err_two, .color_ = etcli::color_mode::always}) == 2);
  REQUIRE(err_two.view().find('\x1b') == std::string_view::npos);
}

TEST_CASE("a deprecated option used under any spelling warns once, with the canonical name, before the handler",
          "[run][deprecation]") {
  calls       seen{};
  page_writer out{};
  page_writer err{};
  auto const  copy = [&](etcli::invocation<tree, copy_index> const&) -> etcli::handler_result {
    ++seen.copy_;
    // The warning is already on stderr when the handler runs.
    seen.err_size_at_call_ = err.size_;
    return {};
  };
  auto const table = etcli::handlers<tree>(etcli::on<"copy">(copy));

  // The long name, the short form, the alias, the negation, and again: one line.
  std::array<std::string_view, 9> const tokens{"--old", "-o", "--ancient", "--no-old", "copy", "--old", "a", "b", "-o"};
  REQUIRE(etcli::run(tree, table, etcli::borrowed_arguments::from_arguments(tokens),
                     etcli::run_options{.stdout_ = out, .stderr_ = err}) == 0);
  REQUIRE(seen.copy_ == 1);
  REQUIRE(err.view() == "warning: '--old' is deprecated\n");
  REQUIRE(seen.err_size_at_call_ == err.size_);
}

TEST_CASE("deprecation warnings follow declaration order, ancestors first", "[run][deprecation]") {
  auto const  ok    = [](etcli::invocation<tree, copy_index> const&) -> etcli::handler_result { return {}; };
  auto const  table = etcli::handlers<tree>(etcli::on<"copy">(ok));
  page_writer out{};
  page_writer err{};
  // Typed in the reverse of declaration order, the child's option first.
  std::array<std::string_view, 6> const tokens{"copy", "--stale", "--older", "--old", "a", "b"};
  REQUIRE(etcli::run(tree, table, etcli::borrowed_arguments::from_arguments(tokens),
                     etcli::run_options{.stdout_ = out, .stderr_ = err}) == 0);
  REQUIRE(err.view() == "warning: '--old' is deprecated\n"
                        "warning: '--older' is deprecated\n"
                        "warning: '--stale' is deprecated\n");

  // Nothing deprecated used, nothing written.
  page_writer                           out_two{};
  page_writer                           err_two{};
  std::array<std::string_view, 3> const plain{"copy", "a", "b"};
  REQUIRE(etcli::run(tree, table, etcli::borrowed_arguments::from_arguments(plain),
                     etcli::run_options{.stdout_ = out_two, .stderr_ = err_two}) == 0);
  REQUIRE(err_two.view().empty());
}

TEST_CASE("dispatch calls the handler and returns what happened", "[run][dispatch]") {
  calls      seen{};
  auto const copy = [&](etcli::invocation<tree, copy_index> const&) -> etcli::handler_result {
    ++seen.copy_;
    return {};
  };
  auto const                            table = etcli::handlers<tree>(etcli::on<"copy">(copy));
  page_writer                           out{};
  std::array<std::string_view, 3> const tokens{"copy", "a", "b"};
  auto const result = etcli::dispatch(tree, table, etcli::borrowed_arguments::from_arguments(tokens), out);
  REQUIRE(result.outcome_ == etcli::dispatch_outcome::handled);
  REQUIRE_FALSE(result.handler_failed());
  REQUIRE(seen.copy_ == 1);
  REQUIRE(out.view().empty());
}

TEST_CASE("dispatch carries a handler's failure and writes nothing for it", "[run][dispatch]") {
  auto const fails = [](etcli::invocation<tree, copy_index> const&) -> etcli::handler_result {
    return std::unexpected(etcli::handler_failure{.name_ = "boom", .message_ = "loudly"});
  };
  auto const                            table = etcli::handlers<tree>(etcli::on<"copy">(fails));
  page_writer                           out{};
  std::array<std::string_view, 3> const tokens{"copy", "a", "b"};
  auto const result = etcli::dispatch(tree, table, etcli::borrowed_arguments::from_arguments(tokens), out);
  REQUIRE(result.outcome_ == etcli::dispatch_outcome::handled);
  REQUIRE(result.handler_failed());
  REQUIRE(result.failure_ == etcli::handler_failure{.name_ = "boom", .message_ = "loudly"});
  REQUIRE(out.view().empty());
}

TEST_CASE("dispatch writes plain help or the parse error to its one writer", "[run][dispatch]") {
  auto const table = etcli::handlers<tree>();

  page_writer                           help_out{};
  std::array<std::string_view, 2> const help{"copy", "--help"};
  auto const helped = etcli::dispatch(tree, table, etcli::borrowed_arguments::from_arguments(help), help_out);
  REQUIRE(helped.outcome_ == etcli::dispatch_outcome::help);
  REQUIRE(help_out.view() == help_text(copy_index));

  page_writer                           bare_out{};
  std::array<std::string_view, 1> const bare{"ping"};
  auto const unhandled = etcli::dispatch(tree, table, etcli::borrowed_arguments::from_arguments(bare), bare_out);
  REQUIRE(unhandled.outcome_ == etcli::dispatch_outcome::no_handler);
  REQUIRE(bare_out.view() == help_text(ping_index));

  page_writer                           error_out{};
  std::array<std::string_view, 1> const bad{"--bogus"};
  auto const failed = etcli::dispatch(tree, table, etcli::borrowed_arguments::from_arguments(bad), error_out);
  REQUIRE(failed.outcome_ == etcli::dispatch_outcome::parse_error);
  REQUIRE(failed.error_.category_ == etcli::parse_error_category::unknown_long_option);
  REQUIRE(error_out.view() == "error: unrecognized option '--bogus'\n");
}

TEST_CASE("dispatch never colours, never warns and never reads a version", "[run][dispatch]") {
  auto const  table = etcli::handlers<tree>();
  page_writer out{};
  // `--version` is only a built-in of `run`: dispatch parses it.
  std::array<std::string_view, 1> const version{"--version"};
  auto const parsed = etcli::dispatch(tree, table, etcli::borrowed_arguments::from_arguments(version), out);
  REQUIRE(parsed.outcome_ == etcli::dispatch_outcome::parse_error);

  // A deprecated option used, and the command has no handler: help only.
  page_writer                           used{};
  std::array<std::string_view, 2> const old{"-o", "ping"};
  auto const result = etcli::dispatch(tree, table, etcli::borrowed_arguments::from_arguments(old), used);
  REQUIRE(result.outcome_ == etcli::dispatch_outcome::no_handler);
  REQUIRE(used.view() == help_text(ping_index));
  REQUIRE(used.view().find('\x1b') == std::string_view::npos);
}

TEST_CASE("stdio_writer writes and flushes a C stream", "[run][writer]") {
  std::FILE* stream = std::tmpfile();
  REQUIRE(stream != nullptr);
  etcli::stdio_writer backing{stream};
  etcli::writer       out{backing};
  REQUIRE(out("hello, "));
  REQUIRE(out(""));
  REQUIRE(out("world"));
  REQUIRE(out.flush());
  std::rewind(stream);
  std::array<char, 32> read{};
  auto const           count = std::fread(read.data(), 1, read.size(), stream);
  std::fclose(stream);
  REQUIRE(std::string_view{read.data(), count} == "hello, world");
}

TEST_CASE("a writer reports a failed write", "[run][writer]") {
  memory_writer<4> small{};
  etcli::writer    out{small};
  REQUIRE(out("abcd"));
  REQUIRE_FALSE(out("e"));
}

// --- a whole run in a static_assert ------------------------------------------------

namespace {

struct constant_run {
  int         code_{};
  std::size_t calls_{};
  bool        saw_typed_result_{};
  bool        out_empty_{};
  bool        err_empty_{};
};

// `tool --profile prod -v copy -f src dst`: the handler is `constexpr`, the
// writers are arrays, and nothing leaves constant evaluation.
consteval auto constant_copy() -> constant_run {
  memory_writer<1024> out{};
  memory_writer<1024> err{};
  std::size_t         count = 0;
  bool                typed = false;
  auto const          copy  = [&](etcli::invocation<tree, copy_index> const& call) -> etcli::handler_result {
    ++count;
    typed = std::get<0>(call.result()) && std::get<3>(call.result()) == "src" && std::get<4>(call.result()) == "dst" &&
            std::get<1>(call.template result<root_index>()) == "prod" && std::get<0>(call.template result<root_index>()) == 1;
    return {};
  };
  auto const                            table = etcli::handlers<tree>(etcli::on<"copy">(copy));
  std::array<std::string_view, 7> const tokens{"--profile", "prod", "-v", "copy", "-f", "src", "dst"};
  auto const                            code = etcli::run(tree, table, etcli::borrowed_arguments::from_arguments(tokens),
                                                          etcli::run_options{.stdout_ = out, .stderr_ = err});
  return {.code_             = code,
          .calls_            = count,
          .saw_typed_result_ = typed,
          .out_empty_        = out.view().empty(),
          .err_empty_        = err.view().empty()};
}

static_assert(constant_copy().code_ == 0);
static_assert(constant_copy().calls_ == 1);
static_assert(constant_copy().saw_typed_result_);
static_assert(constant_copy().out_empty_);
static_assert(constant_copy().err_empty_);

// A parse error, a failure with its message, a deprecation warning and a version
// answer, each against its expected bytes.
consteval auto constant_streams(std::span<std::string_view const> tokens, std::string_view version, bool fail,
                                std::string_view expected_out, std::string_view expected_err, int expected_code) -> bool {
  memory_writer<1024> out{};
  memory_writer<1024> err{};
  auto const          copy = [fail](etcli::invocation<tree, copy_index> const&) -> etcli::handler_result {
    if (fail) {
      return std::unexpected(etcli::handler_failure{.name_ = "boom", .message_ = "loudly"});
    }
    return {};
  };
  auto const table = etcli::handlers<tree>(etcli::on<"copy">(copy));
  auto const code  = etcli::run(tree, table, etcli::borrowed_arguments::from_arguments(tokens),
                                etcli::run_options{.stdout_ = out, .stderr_ = err, .version_ = version});
  return code == expected_code && out.view() == expected_out && err.view() == expected_err;
}

constexpr std::array<std::string_view, 1> bogus{"--bogus"};
constexpr std::array<std::string_view, 3> failing{"copy", "a", "b"};
constexpr std::array<std::string_view, 4> deprecated{"-o", "copy", "a", "b"};
constexpr std::array<std::string_view, 1> version_word{"version"};

static_assert(constant_streams(bogus, {}, false, "", "error: unrecognized option '--bogus'\n", 2));
static_assert(constant_streams(failing, {}, true, "", "error: boom: loudly\n", 1));
static_assert(constant_streams(deprecated, {}, false, "", "warning: '--old' is deprecated\n", 0));
static_assert(constant_streams(version_word, "tool 9", false, "tool 9\n", "", 0));

} // namespace

TEST_CASE("a whole run is checked under static_assert", "[run][constexpr]") {
  static_assert(constant_copy().code_ == 0);
  SUCCEED("compile-time only");
}

// --- no allocation -----------------------------------------------------------------

TEST_CASE("run and dispatch do not allocate", "[run][allocation]") {
  calls      seen{};
  auto const copy = [&seen](etcli::invocation<tree, copy_index> const& call) -> etcli::handler_result {
    ++seen.copy_;
    seen.tags_ = std::get<2>(call.template result<root_index>()).size();
    if (std::get<0>(call.result())) {
      return std::unexpected(etcli::handler_failure{.name_ = "forced", .message_ = "by --force"});
    }
    return {};
  };
  auto const table = etcli::handlers<tree>(etcli::on<"copy">(copy));

  std::array<std::string_view, 8> const ok_tokens{"-t", "a", "-t", "b", "copy", "x", "y", "-o"};
  std::array<std::string_view, 4> const fail_tokens{"copy", "-f", "x", "y"};
  std::array<std::string_view, 2> const help_tokens{"copy", "--help"};
  std::array<std::string_view, 1> const bad_tokens{"--bogus"};
  std::array<std::string_view, 5> const value_tokens{"copy", "--retries", "many", "x", "y"};
  std::array<std::string_view, 1> const version_tokens{"--version"};
  std::array<std::string_view, 1> const ping_tokens{"ping"};
  std::string const                     long_token = "--" + std::string(3000, 'q');
  std::array<std::string_view, 1> const long_tokens{long_token};

  page_writer out{};
  page_writer err{};
  auto const  hook = [](etcli::handler_failure const&, etcli::writer const& stream) -> std::optional<int> {
    static_cast<void>(stream("hooked\n"));
    return 9;
  };
  auto const lookup = [](std::string_view) -> std::optional<std::string_view> { return std::nullopt; };

  // Writers that discard, so the long line does not overflow a fixed array.
  struct sink_all {
    auto operator()(std::string_view text) -> bool {
      count_ += text.size();
      return true;
    }
    std::size_t count_{};
  };
  sink_all discard{};

  std::array<int, 7> codes{};
  etcli_test::allocation_forbidden = true;
  codes[0] =
      etcli::run(tree, table, etcli::borrowed_arguments::from_arguments(ok_tokens),
                 etcli::run_options{.stdout_ = out, .stderr_ = err, .environment_ = lookup, .color_ = etcli::color_mode::always});
  codes[1]              = etcli::run(tree, table, etcli::borrowed_arguments::from_arguments(fail_tokens),
                                     etcli::run_options{.stdout_ = out, .stderr_ = err, .on_handler_failure_ = hook});
  codes[2]              = etcli::run(tree, table, etcli::borrowed_arguments::from_arguments(help_tokens),
                                     etcli::run_options{.stdout_ = out, .stderr_ = err, .color_ = etcli::color_mode::always});
  codes[3]              = etcli::run(tree, table, etcli::borrowed_arguments::from_arguments(bad_tokens),
                                     etcli::run_options{.stdout_ = out, .stderr_ = err});
  codes[4]              = etcli::run(tree, table, etcli::borrowed_arguments::from_arguments(value_tokens),
                                     etcli::run_options{.stdout_ = out, .stderr_ = err});
  codes[5]              = etcli::run(tree, table, etcli::borrowed_arguments::from_arguments(version_tokens),
                                     etcli::run_options{.stdout_ = out, .stderr_ = err, .version_ = "tool 1"});
  codes[6]              = etcli::run(tree, table, etcli::borrowed_arguments::from_arguments(long_tokens),
                                     etcli::run_options{.stdout_ = discard, .stderr_ = discard});
  auto const dispatched = etcli::dispatch(tree, table, etcli::borrowed_arguments::from_arguments(ok_tokens), out);
  auto const failed     = etcli::dispatch(tree, table, etcli::borrowed_arguments::from_arguments(fail_tokens), out);
  auto const helped     = etcli::dispatch(tree, table, etcli::borrowed_arguments::from_arguments(ping_tokens), out);
  etcli_test::allocation_forbidden = false;

  REQUIRE(codes == std::array<int, 7>{0, 9, 0, 2, 2, 0, 2});
  REQUIRE(dispatched.outcome_ == etcli::dispatch_outcome::handled);
  REQUIRE(failed.handler_failed());
  REQUIRE(helped.outcome_ == etcli::dispatch_outcome::no_handler);
  REQUIRE(discard.count_ > 3000);
}

TEST_CASE("symbol names do not spell out the declaration tree", "[run][symbols]") {
  // A tree passed by value is written out in the mangled name of everything
  // that takes it, thousands of characters for this one. By reference the name
  // says only which tree.
  auto const table = etcli::handlers<tree>();
  CHECK(std::string_view{typeid(table).name()}.size() < 512);
}
