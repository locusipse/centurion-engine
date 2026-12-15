// @file complete.t.cpp
// @brief Unit tests for dynamic completion in `etcli.run` — the providers table,
// `complete` and the `__complete` request `run` answers — and the allocation
// guard over the generators.
//
// The scripts the generators write call `<program> __complete <--option>
// <prefix>`; these tests are the program's side of that: what is written, what
// is skipped and what a failing writer does. The writers are fixed arrays, so
// the same calls are checked in a `static_assert`.
#include <catch2/catch_test_macros.hpp>

import std;
import etcli;
import etcli.run;
import etcli.generate;

namespace etcli_test {
extern bool allocation_forbidden;
} // namespace etcli_test

namespace {

constexpr auto tree = etcli::cmd({
    .name_        = "tool",
    .summary_     = "Completion fixture",
    .options_     = etcli::options(etcli::opt({.long_name_  = "--branch",
                                               .value_      = etcli::value_kind::text,
                                               .action_     = etcli::option_action::set,
                                               .completion_ = etcli::dynamic_completion("branches")}),
                                   etcli::opt({.long_name_  = "--mode",
                                               .value_      = etcli::value_kind::choice,
                                               .action_     = etcli::option_action::set,
                                               .completion_ = etcli::choice_completion("fast", "slow")}),
                                   etcli::opt({.long_name_ = "--verbose", .short_name_ = 'v'})),
    .subcommands_ = etcli::subcommands(etcli::cmd({
        .name_    = "fetch",
        .summary_ = "Fetch",
        .options_ = etcli::options(etcli::opt({.long_name_  = "--remote",
                                               .value_      = etcli::value_kind::text,
                                               .action_     = etcli::option_action::set,
                                               .completion_ = etcli::dynamic_completion("remotes")})),
    })),
});

static_assert(etcli::valid(tree));

// A provider offers every branch and leaves the filtering to the shell.
constexpr auto branches = [](std::string_view prefix, etcli::candidate_writer& out) {
  out.add("main");
  out.add("master");
  out.add("feature/x");
  if (!prefix.empty()) {
    out.add(prefix);
  }
};

// One that offers what a shell would expand, and an empty one.
constexpr auto remotes = [](std::string_view, etcli::candidate_writer& out) {
  out.add("origin");
  out.add("$(touch pwned)");
  out.add("`id`");
  out.add("two words");
  out.add("semi;colon");
  out.add("new\nline");
  out.add("");
  out.add("upstream");
};

constexpr auto table = etcli::providers<tree>(etcli::provide<"branches">(branches), etcli::provide<"remotes">(remotes));

// What a writer saw: the text, how many flushes and whether to refuse writes.
struct page_writer {
  std::array<char, 512> text_{};
  std::size_t           size_{0};
  std::size_t           flushes_{0};
  std::size_t           refuse_after_{std::numeric_limits<std::size_t>::max()};
  std::size_t           writes_{0};

  constexpr auto operator()(std::string_view part) -> bool {
    if (writes_++ >= refuse_after_) {
      return false;
    }
    for (char const character : part) {
      text_.at(size_++) = character;
    }
    return true;
  }
  constexpr auto flush() -> bool {
    ++flushes_;
    return true;
  }
  [[nodiscard]] constexpr auto view() const -> std::string_view {
    return {text_.data(), size_};
  }
};

// The request of a generated script, in a constant expression.
consteval auto answers(std::span<std::string_view const> words, std::string_view expected) -> bool {
  page_writer out{};
  auto const  ok = etcli::complete(tree, table, etcli::borrowed_arguments::from_arguments(words), out);
  return ok && out.view() == expected && out.flushes_ == 1;
}

constexpr std::array<std::string_view, 2> branch_request{"--branch", "ma"};
constexpr std::array<std::string_view, 2> remote_request{"--remote", ""};

static_assert(answers(branch_request, "main\nmaster\nfeature/x\nma\n"));
// The safe candidates are written, in order; the others are skipped, not changed.
static_assert(answers(remote_request, "origin\nupstream\n"));

} // namespace

TEST_CASE("complete writes the provider's candidates, one per line", "[complete]") {
  page_writer                     out{};
  std::array<std::string_view, 2> words{"--branch", "ma"};
  REQUIRE(etcli::complete(tree, table, etcli::borrowed_arguments::from_arguments(words), out));
  CHECK(out.view() == "main\nmaster\nfeature/x\nma\n");
  CHECK(out.flushes_ == 1);
}

TEST_CASE("a missing prefix is the empty prefix", "[complete]") {
  page_writer                     out{};
  std::array<std::string_view, 1> words{"--branch"};
  REQUIRE(etcli::complete(tree, table, etcli::borrowed_arguments::from_arguments(words), out));
  CHECK(out.view() == "main\nmaster\nfeature/x\n");
}

TEST_CASE("an option anywhere in the tree names its provider", "[complete]") {
  page_writer                     out{};
  std::array<std::string_view, 2> words{"--remote", "o"};
  REQUIRE(etcli::complete(tree, table, etcli::borrowed_arguments::from_arguments(words), out));
  CHECK(out.view() == "origin\nupstream\n");
}

TEST_CASE("words after the prefix are ignored", "[complete]") {
  page_writer                     out{};
  std::array<std::string_view, 4> words{"--branch", "", "--mode", "fast"};
  REQUIRE(etcli::complete(tree, table, etcli::borrowed_arguments::from_arguments(words), out));
  CHECK(out.view() == "main\nmaster\nfeature/x\n");
}

TEST_CASE("nothing is written, and nothing flushed, when nothing answers", "[complete]") {
  auto const check = [](std::span<std::string_view const> words) {
    page_writer out{};
    REQUIRE(etcli::complete(tree, table, etcli::borrowed_arguments::from_arguments(words), out));
    CHECK(out.size_ == 0);
    CHECK(out.flushes_ == 0);
  };
  std::array<std::string_view, 0> none{};
  check(none);
  std::array<std::string_view, 2> unknown{"--nope", "x"};
  check(unknown);
  std::array<std::string_view, 2> not_dynamic{"--mode", "f"};
  check(not_dynamic);
  std::array<std::string_view, 2> flag{"--verbose", ""};
  check(flag);
  std::array<std::string_view, 2> short_form{"-v", ""};
  check(short_form);
  std::array<std::string_view, 2> command{"fetch", ""};
  check(command);

  // An empty reference completes nothing, and so does a table that lacks the provider.
  page_writer                     out{};
  std::array<std::string_view, 2> words{"--branch", ""};
  REQUIRE(etcli::complete(tree, etcli::provider_ref{}, etcli::borrowed_arguments::from_arguments(words), out));
  CHECK(out.size_ == 0);
  constexpr auto only_remotes = etcli::providers<tree>(etcli::provide<"remotes">(remotes));
  REQUIRE(etcli::complete(tree, only_remotes, etcli::borrowed_arguments::from_arguments(words), out));
  CHECK(out.size_ == 0);
  CHECK(out.flushes_ == 0);
}

TEST_CASE("a candidate a shell would expand is skipped and counted", "[complete]") {
  page_writer             out{};
  etcli::candidate_writer candidates{out};
  CHECK(candidates.add("plain-name_1.2/x@y%z+w,v=u"));
  for (std::string_view const hostile : {"",
                                         "$(id)",
                                         "`id`",
                                         "a b",
                                         "a;b",
                                         "a|b",
                                         "a&b",
                                         "a>b",
                                         "a<b",
                                         "a'b",
                                         "a\"b",
                                         "a\\b",
                                         "a*b",
                                         "a?b",
                                         "a[b",
                                         "a~b",
                                         "a#b",
                                         "a!b",
                                         "a{b}",
                                         "a(b)",
                                         "a$b",
                                         "a\nb",
                                         "a\tb",
                                         "a\x01"
                                         "b"}) {
    CHECK_FALSE(candidates.add(hostile));
  }
  CHECK(candidates.written() == 1);
  CHECK(candidates.skipped() == 24);
  CHECK(out.view() == "plain-name_1.2/x@y%z+w,v=u\n");
}

TEST_CASE("a write that fails is reported and ends the writing", "[complete]") {
  page_writer out{};
  out.refuse_after_ = 2; // the second candidate's text
  std::array<std::string_view, 2> words{"--branch", ""};
  CHECK_FALSE(etcli::complete(tree, table, etcli::borrowed_arguments::from_arguments(words), out));
  CHECK(out.view() == "main\n");
  CHECK(out.flushes_ == 0);
  CHECK(out.writes_ == 3); // nothing is attempted after the first refusal
}

TEST_CASE("a provider the tree does not use is allowed to be absent", "[complete]") {
  // `remotes` has no entry here, and the tree still declares it.
  constexpr auto                  partial = etcli::providers<tree>(etcli::provide<"branches">(branches));
  page_writer                     out{};
  std::array<std::string_view, 2> words{"--remote", ""};
  REQUIRE(etcli::complete(tree, partial, etcli::borrowed_arguments::from_arguments(words), out));
  CHECK(out.size_ == 0);
}

TEST_CASE("run answers __complete first", "[complete][run]") {
  static int handled = 0;
  handled            = 0;
  auto const handler = [](etcli::invocation<tree, 0> const&) -> etcli::handler_result {
    ++handled;
    return {};
  };
  auto const handlers = etcli::handlers<tree>(etcli::on<"">(handler));

  auto const run_with = [&](std::span<std::string_view const> tokens, etcli::provider_ref providers, page_writer& out,
                            page_writer& err, std::string_view version = {}) {
    return etcli::run(tree, handlers, etcli::borrowed_arguments::from_arguments(tokens),
                      etcli::run_options{.stdout_ = out, .stderr_ = err, .version_ = version, .providers_ = providers});
  };

  {
    page_writer                     out{};
    page_writer                     err{};
    std::array<std::string_view, 3> tokens{"__complete", "--branch", "ma"};
    CHECK(run_with(tokens, table, out, err) == 0);
    CHECK(out.view() == "main\nmaster\nfeature/x\nma\n");
    CHECK(err.size_ == 0);
    CHECK(handled == 0);
  }
  {
    // No providers: nothing is written and the run still succeeds.
    page_writer                     out{};
    page_writer                     err{};
    std::array<std::string_view, 3> tokens{"__complete", "--branch", "ma"};
    CHECK(run_with(tokens, {}, out, err) == 0);
    CHECK(out.size_ == 0);
    CHECK(err.size_ == 0);
  }
  {
    // No matching option, a bare request, and a request with hostile words: all
    // succeed and write nothing, and none is parsed as arguments of the program.
    page_writer                     out{};
    page_writer                     err{};
    std::array<std::string_view, 3> unknown{"__complete", "--nope", "x"};
    CHECK(run_with(unknown, table, out, err) == 0);
    std::array<std::string_view, 1> bare{"__complete"};
    CHECK(run_with(bare, table, out, err) == 0);
    std::array<std::string_view, 4> hostile{"__complete", "--help", "--version", "--"};
    CHECK(run_with(hostile, table, out, err, "tool 1") == 0);
    CHECK(out.size_ == 0);
    CHECK(err.size_ == 0);
    CHECK(handled == 0);
  }
  {
    // It is answered before `--version`, and only as the first token.
    page_writer                     out{};
    page_writer                     err{};
    std::array<std::string_view, 2> tokens{"__complete", "--version"};
    CHECK(run_with(tokens, table, out, err, "tool 1") == 0);
    CHECK(out.size_ == 0);
    std::array<std::string_view, 2> later{"--verbose", "__complete"};
    CHECK(run_with(later, table, out, err) == 2); // `__complete` is not a command here
    CHECK(err.size_ > 0);
  }
  {
    // A write that fails gives the write-error code.
    page_writer out{};
    page_writer err{};
    out.refuse_after_ = 0;
    std::array<std::string_view, 3> tokens{"__complete", "--branch", ""};
    CHECK(run_with(tokens, table, out, err) == 1);
  }
}

TEST_CASE("the generators and complete never allocate", "[complete][allocation]") {
  constexpr std::array<std::string_view, 2> words{"--remote", "o"};
  static std::array<char, 1U << 16U>        storage;
  static std::array<char, 8>                tiny;
  page_writer                               out{};
  constexpr auto                            artifact = etcli::man_page_artifact<tree, "fetch">();

  std::size_t required             = 0;
  etcli_test::allocation_forbidden = true;
  {
    etcli::text_sink big{storage};
    etcli::text_sink small{tiny};
    required += etcli::completion_script<etcli::shell::bash>(tree, big).required_;
    required += etcli::completion_script<etcli::shell::zsh>(tree, small).required_;
    etcli::text_sink big_fish{storage};
    required += etcli::completion_script<etcli::shell::fish>(tree, big_fish).required_;
    etcli::text_sink pages{storage};
    required += etcli::man_pages(tree, etcli::no_docs, pages).required_;
    etcli::text_sink cramped{tiny};
    required += etcli::man_pages(tree, etcli::no_docs, cramped).required_;
    etcli::text_sink schema{storage};
    required += etcli::schema_json(tree, etcli::no_docs, schema, {.include_command_tree_ = true}).required_;
    etcli::text_sink cramped_schema{tiny};
    required += etcli::schema_json(tree, etcli::no_docs, cramped_schema).required_;
    required += static_cast<std::size_t>(etcli::complete(tree, table, etcli::borrowed_arguments::from_arguments(words), out));
    required += artifact.data_.size();
  }
  etcli_test::allocation_forbidden = false;
  CHECK(required > 0);
  CHECK(out.view() == "origin\nupstream\n");
}
