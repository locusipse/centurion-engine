#include <catch2/catch_test_macros.hpp>

import std;
import etcli;

// ---------------------------------------------------------------------------
// Parser robustness — adversarial and boundary inputs.
//
// This suite realizes the test-spec scenario "Edge path — parser remains safe
// and allocation-free" (slug: parser-robustness). It feeds the whole Milestone-2
// parser (`etcli::parse<Tree>(cursor)` over a fixed representative tree) the
// nasty inputs a fuzzer would generate — empty argv, lone/repeated `--`, bare and
// over-long dashes, `=`-only bundles, huge tokens, over-capacity option and
// positional storms, embedded NUL and high bytes, empty tokens, and a null
// `argv[i]` — and asserts every one returns a *structured* result rather than a
// crash, out-of-bounds access, or undefined behavior. Built under the `asan` and
// `ubsan` presets these same cases become live ASan/UBSan checks.
//
// The allocation dimension is co-verified for the guarded cases below; the fuzz
// replay at the end is excluded because its caller-side token splitting allocates.
// The guard uses operator-new overrides from `allocation_guard.cpp`, and this file
// arms their external-linkage `allocation_forbidden` toggle. A boundary input that
// heap-allocated would abort under the guard, so "safe" and "allocation-free at
// every boundary" are
// proven together, exactly as the scenario name demands. Values are captured into
// plain locals before the guard is disarmed so the subsequent Catch2 `REQUIRE`
// machinery — which does allocate — never trips it, matching the pattern the
// existing allocation tests use.
//
// Pre-order node indices of the representative tree below: 0 = tool (root),
// 1 = copy, 2 = ping. copy's local options are --force/-f (0), --output/-o (1),
// --include/-I (2); its positionals are source (0), dest (1), and extra (2, a
// variadic tail, max 3). All three positionals are optional here on purpose: this
// suite isolates *safety* under adversarial input, so bare-command boundary cases
// (a lone `--`, a value at end of input) must not be confounded by a
// missing-required-positional error — required-positional semantics are covered
// by the allocation guard and the parse-error suite.
// ---------------------------------------------------------------------------

namespace etcli_test {
// Defined with external linkage in allocation_guard.cpp; arming it forbids heap
// allocation until it is cleared again.
extern bool allocation_forbidden;
} // namespace etcli_test

namespace {

using etcli_test::allocation_forbidden;

// A fixed representative tree spanning the grammar surface the robustness
// scenario stresses: an inherited root value option, a subcommand with a flag, a
// value option, a repeatable value option, and optional positionals including a
// bounded variadic tail, plus an argument-less leaf so a stray token has no
// positional to absorb it.
constexpr auto representative_tree = etcli::cmd({
    .name_        = "tool",
    .summary_     = "Parser-robustness tree",
    .options_     = etcli::options(etcli::opt(
        {.long_name_ = "--config", .short_name_ = 'c', .value_ = etcli::value_kind::text, .action_ = etcli::option_action::set})),
    .subcommands_ = etcli::subcommands(
        etcli::cmd({
            .name_        = "copy",
            .summary_     = "Copy files",
            .aliases_     = etcli::command_aliases("cp"),
            .options_     = etcli::options(etcli::opt({.long_name_  = "--force",
                                                       .short_name_ = 'f',
                                                       .value_      = etcli::value_kind::boolean,
                                                       .action_     = etcli::option_action::set_true}),
                                           etcli::opt({.long_name_  = "--output",
                                                       .short_name_ = 'o',
                                                       .value_      = etcli::value_kind::text,
                                                       .action_     = etcli::option_action::set}),
                                           etcli::opt({.long_name_  = "--include",
                                                       .short_name_ = 'I',
                                                       .value_      = etcli::value_kind::text,
                                                       .action_     = etcli::option_action::append})),
            .positionals_ = etcli::positionals(
                etcli::pos({.name_ = "source", .value_ = etcli::value_kind::text, .required_ = false}),
                etcli::pos({.name_ = "dest", .value_ = etcli::value_kind::text, .required_ = false}),
                etcli::pos({.name_ = "extra", .value_ = etcli::value_kind::text, .required_ = false, .maximum_count_ = 3})),
        }),
        etcli::cmd({
            .name_    = "ping",
            .summary_ = "Argument-less leaf command",
        })),
});

// Parse borrowed arguments with the guard armed and default stores, capturing the
// whole bounded state before disarming so the caller's assertions never allocate
// while the guard is live. Returns by value; the returned aggregate is a
// fixed-capacity value with borrowed views, so the copy allocates nothing either.
template <auto Tree>
[[nodiscard]] auto guarded_parse(etcli::borrowed_arguments const& arguments) {
  allocation_forbidden = true;
  etcli::argument_cursor cursor{arguments};
  auto                   state = etcli::parse<Tree>(cursor);
  allocation_forbidden         = false;
  return state;
}

// As guarded_parse, but with explicit, deliberately small occurrence stores so a
// modest token count exercises the `capacity_exceeded` path without a huge argv.
// MaxDepth is a fixed 8, comfortably above the representative tree's depth of 2.
template <auto Tree, std::size_t MaxOptions, std::size_t MaxPositionals>
[[nodiscard]] auto guarded_parse_bounded(etcli::borrowed_arguments const& arguments) {
  allocation_forbidden = true;
  etcli::argument_cursor cursor{arguments};
  auto                   state = etcli::parse<Tree, 8, MaxOptions, MaxPositionals>(cursor);
  allocation_forbidden         = false;
  return state;
}

} // namespace

TEST_CASE("empty and null argv parse to the bare root without allocating", "[parser-robustness][boundary]") {
  SECTION("zero-length argv") {
    char const* raw[]     = {"tool"};
    auto const  arguments = etcli::borrowed_arguments::from_process(1, raw);
    auto const  state     = guarded_parse<representative_tree>(arguments);
    REQUIRE(state.command_index() == 0);
    REQUIRE_FALSE(state.failed());
    REQUIRE_FALSE(state.terminated());
  }

  SECTION("non-positive argc with a garbage pointer") {
    auto const arguments = etcli::borrowed_arguments::from_process(0, nullptr);
    auto const state     = guarded_parse<representative_tree>(arguments);
    REQUIRE(state.command_index() == 0);
    REQUIRE_FALSE(state.failed());
  }

  SECTION("a null argv element is read as an empty token, not dereferenced") {
    char const* raw[]     = {"tool", nullptr, "copy"};
    auto const  arguments = etcli::borrowed_arguments::from_process(3, raw);
    auto const  state     = guarded_parse<representative_tree>(arguments);
    // The empty token names no subcommand and is not an option, so it is a plain
    // token; `copy` after it is still a command word (command words stand
    // anywhere before `--`), and the empty token becomes `copy`'s first
    // positional. No dereference of the null element occurs.
    REQUIRE(state.command_index() == 1);
    REQUIRE_FALSE(state.failed());
    REQUIRE(state.positional_present(0));
    REQUIRE(state.positional_value(0).empty());
  }
}

TEST_CASE("bare, repeated, and over-long dash tokens stay structured", "[parser-robustness][boundary]") {
  SECTION("only `--` terminates option recognition with no error") {
    char const* raw[]     = {"tool", "copy", "--"};
    auto const  arguments = etcli::borrowed_arguments::from_process(3, raw);
    auto const  state     = guarded_parse<representative_tree>(arguments);
    REQUIRE(state.command_index() == 1);
    REQUIRE(state.terminated());
    REQUIRE_FALSE(state.failed());
  }

  SECTION("`--` repeated: the first terminates, the second is a positional") {
    char const* raw[]     = {"tool", "copy", "--", "--"};
    auto const  arguments = etcli::borrowed_arguments::from_process(4, raw);
    auto const  state     = guarded_parse<representative_tree>(arguments);
    REQUIRE(state.terminated());
    // The literal second `--` lands in the source positional.
    REQUIRE(state.positional_value(0) == "--");
    REQUIRE_FALSE(state.failed());
  }

  SECTION("a lone `-` is a positional, not an option") {
    char const* raw[]     = {"tool", "copy", "-"};
    auto const  arguments = etcli::borrowed_arguments::from_process(3, raw);
    auto const  state     = guarded_parse<representative_tree>(arguments);
    REQUIRE(state.positional_value(0) == "-");
    REQUIRE_FALSE(state.failed());
  }

  SECTION("`---` is a long option that matches nothing") {
    char const* raw[]     = {"tool", "copy", "---"};
    auto const  arguments = etcli::borrowed_arguments::from_process(3, raw);
    auto const  state     = guarded_parse<representative_tree>(arguments);
    REQUIRE(state.failed());
    REQUIRE(state.error().category() == etcli::parse_error_category::unknown_long_option);
  }
}

TEST_CASE("degenerate `=` and empty-name option shapes never crash", "[parser-robustness][boundary]") {
  SECTION("`-=` is an unknown short option") {
    char const* raw[]     = {"tool", "copy", "-="};
    auto const  arguments = etcli::borrowed_arguments::from_process(3, raw);
    auto const  state     = guarded_parse<representative_tree>(arguments);
    REQUIRE(state.failed());
    REQUIRE(state.error().category() == etcli::parse_error_category::unknown_short_option);
  }

  SECTION("`--=` is an unknown long option") {
    char const* raw[]     = {"tool", "copy", "--="};
    auto const  arguments = etcli::borrowed_arguments::from_process(3, raw);
    auto const  state     = guarded_parse<representative_tree>(arguments);
    REQUIRE(state.failed());
    REQUIRE(state.error().category() == etcli::parse_error_category::unknown_long_option);
  }

  SECTION("`--=value` is an unknown long option, not a crash on the empty name") {
    char const* raw[]     = {"tool", "copy", "--=value"};
    auto const  arguments = etcli::borrowed_arguments::from_process(3, raw);
    auto const  state     = guarded_parse<representative_tree>(arguments);
    REQUIRE(state.failed());
    REQUIRE(state.error().category() == etcli::parse_error_category::unknown_long_option);
  }

  SECTION("an empty-string token is a positional") {
    char const* raw[]     = {"tool", "copy", ""};
    auto const  arguments = etcli::borrowed_arguments::from_process(3, raw);
    auto const  state     = guarded_parse<representative_tree>(arguments);
    REQUIRE(state.positional_present(0));
    REQUIRE(state.positional_value(0).empty());
    REQUIRE_FALSE(state.failed());
  }
}

TEST_CASE("an option value that is exactly `--` binds literally", "[parser-robustness][boundary]") {
  // `--output --` must bind the literal `--` as the value, not treat it as the
  // end-of-options terminator: the value slot is consumed positionally.
  char const* raw[]     = {"tool", "copy", "--output", "--", "src.txt"};
  auto const  arguments = etcli::borrowed_arguments::from_process(5, raw);
  auto const  state     = guarded_parse<representative_tree>(arguments);
  REQUIRE(state.option_value(1, 1) == "--");
  REQUIRE(state.positional_value(0) == "src.txt");
  REQUIRE_FALSE(state.terminated());
  REQUIRE_FALSE(state.failed());
}

TEST_CASE("an empty attached option value remains a matched value occurrence", "[parser-robustness][boundary]") {
  char const* raw[]     = {"tool", "copy", "--output="};
  auto const  arguments = etcli::borrowed_arguments::from_process(3, raw);
  auto const  state     = guarded_parse<representative_tree>(arguments);
  REQUIRE(state.option_present(1, 1));
  REQUIRE(state.option_count(1, 1) == 1);
  REQUIRE(state.option_value(1, 1).empty());
  REQUIRE(state.options()[0].has_value());
  REQUIRE_FALSE(state.failed());
}

TEST_CASE("extremely long runtime tokens are borrowed whole, never truncated", "[parser-robustness][boundary]") {
  // Runtime argv tokens are unbounded borrowed views; only declaration text is
  // capped at max_text. A token far longer than max_text must parse and borrow
  // without overflowing anything. Built before the guard is armed.
  std::string const huge(8192, 'a');
  char const* const huge_c = huge.c_str();

  SECTION("as a command-position token: an unknown command naming it") {
    char const* raw[]     = {"tool", huge_c};
    auto const  arguments = etcli::borrowed_arguments::from_process(2, raw);
    auto const  state     = guarded_parse<representative_tree>(arguments);
    REQUIRE(state.failed());
    REQUIRE(state.error().category() == etcli::parse_error_category::unknown_command);
  }

  SECTION("as an option value: borrowed verbatim at full length") {
    char const* raw[]     = {"tool", "copy", "--output", huge_c};
    auto const  arguments = etcli::borrowed_arguments::from_process(4, raw);
    auto const  state     = guarded_parse<representative_tree>(arguments);
    REQUIRE(state.option_value(1, 1).size() == huge.size());
    REQUIRE_FALSE(state.failed());
  }

  SECTION("as a positional: borrowed verbatim at full length") {
    char const* raw[]     = {"tool", "copy", huge_c};
    auto const  arguments = etcli::borrowed_arguments::from_process(3, raw);
    auto const  state     = guarded_parse<representative_tree>(arguments);
    REQUIRE(state.positional_value(0).size() == huge.size());
    REQUIRE_FALSE(state.failed());
  }
}

TEST_CASE("over-capacity option and positional storms report capacity_exceeded", "[parser-robustness][boundary][capacity]") {
  SECTION("many repeated options past the default store overflow cleanly") {
    // 40 `-f` occurrences against the default option store (32): the parser must
    // stop at capacity_exceeded, never write past the fixed store.
    std::array<char const*, 42> raw{};
    raw[0] = "tool";
    raw[1] = "copy";
    for (std::size_t index = 2; index < raw.size(); ++index) {
      raw[index] = "-f";
    }
    auto const arguments = etcli::borrowed_arguments::from_process(static_cast<int>(raw.size()), raw.data());
    auto const state     = guarded_parse<representative_tree>(arguments);
    REQUIRE(state.failed());
    REQUIRE(state.error().category() == etcli::parse_error_category::capacity_exceeded);
  }

  SECTION("a two-slot option store overflows on the third occurrence") {
    char const* raw[]     = {"tool", "copy", "-f", "-f", "-f"};
    auto const  arguments = etcli::borrowed_arguments::from_process(5, raw);
    auto const  state     = guarded_parse_bounded<representative_tree, 2, 32>(arguments);
    REQUIRE(state.failed());
    REQUIRE(state.error().category() == etcli::parse_error_category::capacity_exceeded);
  }

  SECTION("more positionals than declared slots is too_many_positionals") {
    // ping is an argument-less leaf; any trailing token is surplus.
    char const* raw[]     = {"tool", "ping", "extra"};
    auto const  arguments = etcli::borrowed_arguments::from_process(3, raw);
    auto const  state     = guarded_parse<representative_tree>(arguments);
    REQUIRE(state.command_index() == 2);
    REQUIRE(state.failed());
    REQUIRE(state.error().category() == etcli::parse_error_category::too_many_positionals);
  }

  SECTION("a two-slot positional store overflows before the slots are exhausted") {
    char const* raw[]     = {"tool", "copy", "a", "b", "c"};
    auto const  arguments = etcli::borrowed_arguments::from_process(5, raw);
    auto const  state     = guarded_parse_bounded<representative_tree, 32, 2>(arguments);
    REQUIRE(state.failed());
    REQUIRE(state.error().category() == etcli::parse_error_category::capacity_exceeded);
  }
}

TEST_CASE("embedded NUL and high bytes are handled as opaque bytes, never as text", "[parser-robustness][boundary][bytes]") {
  // The parser walks bytes, not text. The span factory lets tokens carry embedded
  // NUL and non-ASCII bytes that a C-string argv could never express; ASan/UBSan
  // must see no out-of-bounds read while these are matched and borrowed.
  static constexpr char nul_token[]  = {'a', '\0', 'b', 'c'};
  static constexpr char high_token[] = {static_cast<char>(0xFF), static_cast<char>(0x80), static_cast<char>(0x01)};
  static constexpr char dash_nul[]   = {'-', '\0'};
  static constexpr char dash_high[]  = {'-', static_cast<char>(0xFE)};

  SECTION("byte-laden positionals are borrowed at full length") {
    std::array<std::string_view, 3> tokens{
        std::string_view{"copy"},
        std::string_view{nul_token, sizeof nul_token},
        std::string_view{high_token, sizeof high_token},
    };
    auto const arguments = etcli::borrowed_arguments::from_arguments(tokens);
    auto const state     = guarded_parse<representative_tree>(arguments);
    REQUIRE(state.command_index() == 1);
    REQUIRE(state.positional_value(0).size() == sizeof nul_token);
    REQUIRE(state.positional_value(1).size() == sizeof high_token);
    REQUIRE_FALSE(state.failed());
  }

  SECTION("a dash followed by a NUL byte is an unknown short option") {
    std::array<std::string_view, 2> tokens{
        std::string_view{"copy"},
        std::string_view{dash_nul, sizeof dash_nul},
    };
    auto const arguments = etcli::borrowed_arguments::from_arguments(tokens);
    auto const state     = guarded_parse<representative_tree>(arguments);
    REQUIRE(state.failed());
    REQUIRE(state.error().category() == etcli::parse_error_category::unknown_short_option);
  }

  SECTION("a dash followed by a high byte is an unknown short option") {
    std::array<std::string_view, 2> tokens{
        std::string_view{"copy"},
        std::string_view{dash_high, sizeof dash_high},
    };
    auto const arguments = etcli::borrowed_arguments::from_arguments(tokens);
    auto const state     = guarded_parse<representative_tree>(arguments);
    REQUIRE(state.failed());
    REQUIRE(state.error().category() == etcli::parse_error_category::unknown_short_option);
  }
}

TEST_CASE("tokens shaped like every option form but matching nothing are classified", "[parser-robustness][boundary]") {
  SECTION("an unknown long option") {
    char const* raw[]     = {"tool", "copy", "--nope"};
    auto const  arguments = etcli::borrowed_arguments::from_process(3, raw);
    auto const  state     = guarded_parse<representative_tree>(arguments);
    REQUIRE(state.error().category() == etcli::parse_error_category::unknown_long_option);
  }

  SECTION("an unknown long option with an attached value") {
    char const* raw[]     = {"tool", "copy", "--nope=value"};
    auto const  arguments = etcli::borrowed_arguments::from_process(3, raw);
    auto const  state     = guarded_parse<representative_tree>(arguments);
    REQUIRE(state.error().category() == etcli::parse_error_category::unknown_long_option);
  }

  SECTION("an unknown short option") {
    char const* raw[]     = {"tool", "copy", "-z"};
    auto const  arguments = etcli::borrowed_arguments::from_process(3, raw);
    auto const  state     = guarded_parse<representative_tree>(arguments);
    REQUIRE(state.error().category() == etcli::parse_error_category::unknown_short_option);
  }

  SECTION("a value-taking option with no value at end of input") {
    char const* raw[]     = {"tool", "copy", "--output"};
    auto const  arguments = etcli::borrowed_arguments::from_process(3, raw);
    auto const  state     = guarded_parse<representative_tree>(arguments);
    REQUIRE(state.error().category() == etcli::parse_error_category::missing_option_value);
  }

  SECTION("a flag option given an unexpected attached value") {
    char const* raw[]     = {"tool", "copy", "--force=on"};
    auto const  arguments = etcli::borrowed_arguments::from_process(3, raw);
    auto const  state     = guarded_parse<representative_tree>(arguments);
    REQUIRE(state.error().category() == etcli::parse_error_category::unexpected_option_value);
  }
}

TEST_CASE("the fuzz seed corpus replays deterministically through the parser", "[parser-robustness][fuzz-replay]") {
  // The libFuzzer harness (tests/fuzz/token_fuzzer.cpp) splits its byte input on
  // NUL into argv tokens and runs the representative tree. This case replays the
  // same seed shapes deterministically under the normal debug/asan/ubsan gates,
  // so the seed inputs are exercised even when fuzzers are not built. Each seed is
  // a NUL-separated token block; splitting mirrors the harness.
  auto const split_and_parse = [](std::string_view blob) {
    std::vector<std::string_view> tokens;
    std::size_t                   start = 0;
    for (std::size_t index = 0; index <= blob.size(); ++index) {
      if (index == blob.size() || blob[index] == '\0') {
        if (index > start) {
          tokens.emplace_back(blob.substr(start, index - start));
        }
        start = index + 1;
      }
    }
    auto const             arguments = etcli::borrowed_arguments::from_arguments(tokens);
    etcli::argument_cursor cursor{arguments};
    auto const             state = etcli::parse<representative_tree>(cursor);
    // Touch a representative span of accessors so the whole state is materialized.
    return state.command_index() + state.options().size() + state.positionals().size() + (state.failed() ? 1U : 0U) +
           (state.terminated() ? 1U : 0U);
  };

  using namespace std::string_view_literals;
  auto const seeds = std::to_array<std::string_view>({
      "copy\0-f\0-o\0out.txt\0src.txt"sv,
      "copy\0--\0src\0dst"sv,
      "cp\0-vf\0-Ihdr.h"sv,
      "bogus"sv,
      "copy\0--output\0--\0src"sv,
      "ping\0surplus"sv,
      ""sv,
  });

  for (auto const seed : seeds) {
    // The contract under test is "does not crash / trap"; any finite sum is a
    // pass. ASan and UBSan supply the real verdict when this runs under their
    // presets; allocation coverage uses separately guarded cases above.
    REQUIRE(split_and_parse(seed) < std::numeric_limits<std::size_t>::max());
  }
}
