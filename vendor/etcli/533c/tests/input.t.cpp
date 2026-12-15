#include <catch2/catch_test_macros.hpp>

import std;
import etcli;

namespace {

// ---------------------------------------------------------------------------
// Compile-time behavior over a string_view span backing.
//
// The span factories are `constexpr`-friendly, so the whole peek/advance/
// remaining contract is exercised in constant evaluation, which also proves the
// types carry no runtime-only storage.
// ---------------------------------------------------------------------------

constexpr std::array<std::string_view, 3> tokens{"config", "set", "--force"};

constexpr auto args = etcli::borrowed_arguments::from_arguments(tokens);
static_assert(args.size() == 3);
static_assert(!args.empty());
static_assert(args.program_name().empty());
static_assert(args[0] == "config");
static_assert(args[2] == "--force");
static_assert(args.at(3) == std::nullopt);

// A span factory with an explicit program name exposes it separately from the
// token sequence.
constexpr auto named = etcli::borrowed_arguments::from_arguments(std::string_view{"tool"}, tokens);
static_assert(named.program_name() == "tool");
static_assert(named.size() == 3);

// Cursor peek/advance/remaining/exhaustion in constant evaluation.
consteval auto walk_all() -> std::size_t {
  etcli::argument_cursor cursor{args};
  std::size_t            consumed = 0;
  while (!cursor.exhausted()) {
    (void)cursor.advance();
    ++consumed;
  }
  return consumed;
}
static_assert(walk_all() == 3);

consteval auto lookahead_ok() -> bool {
  etcli::argument_cursor cursor{args};
  return cursor.peek() == "config" && cursor.peek(1) == std::optional<std::string_view>{"set"} && cursor.peek(3) == std::nullopt;
}
static_assert(lookahead_ok());

// `from_process` is itself `constexpr`, so adapting an argc/argv pair and reading
// its tokens is a constant expression. Exercising it over a `constexpr` argv keeps
// that claim load-bearing rather than only runtime-tested: `argv[0]` becomes the
// program name and `argv[1..)` the tokens, all resolved at compile time.
constexpr char const* process_argv[] = {"tool", "build", "--release"};
constexpr auto        process_args   = etcli::borrowed_arguments::from_process(3, process_argv);
static_assert(process_args.program_name() == "tool");
static_assert(process_args.size() == 2);
static_assert(process_args[0] == "build");
static_assert(process_args[1] == "--release");
static_assert(process_args.at(2) == std::nullopt);

} // namespace

TEST_CASE("borrowed_arguments adapts a raw argc/argv pair", "[input][argv]") {
  char const* raw[]     = {"tool", "config", "set", "--force"};
  auto const  arguments = etcli::borrowed_arguments::from_process(4, raw);

  REQUIRE(arguments.program_name() == "tool");
  REQUIRE(arguments.size() == 3);
  REQUIRE_FALSE(arguments.empty());
  REQUIRE(arguments[0] == "config");
  REQUIRE(arguments[1] == "set");
  REQUIRE(arguments[2] == "--force");
  REQUIRE(arguments.at(3) == std::nullopt);
}

TEST_CASE("borrowed_arguments adapts a string_view span", "[input][span]") {
  std::array<std::string_view, 2> const span_tokens{"build", "--release"};
  auto const                            arguments = etcli::borrowed_arguments::from_arguments(span_tokens);

  REQUIRE(arguments.program_name().empty());
  REQUIRE(arguments.size() == 2);
  REQUIRE(arguments[0] == "build");
  REQUIRE(arguments[1] == "--release");
}

TEST_CASE("from_process handles empty and single-element argv", "[input][argv][edge]") {
  SECTION("no arguments at all") {
    auto const arguments = etcli::borrowed_arguments::from_process(0, nullptr);
    REQUIRE(arguments.program_name().empty());
    REQUIRE(arguments.empty());
    REQUIRE(arguments.size() == 0);
  }

  SECTION("only the program name") {
    char const* raw[]     = {"tool"};
    auto const  arguments = etcli::borrowed_arguments::from_process(1, raw);
    REQUIRE(arguments.program_name() == "tool");
    REQUIRE(arguments.empty());
    REQUIRE(arguments.size() == 0);
  }

  SECTION("a single argument token") {
    char const* raw[]     = {"tool", "run"};
    auto const  arguments = etcli::borrowed_arguments::from_process(2, raw);
    REQUIRE(arguments.program_name() == "tool");
    REQUIRE(arguments.size() == 1);
    REQUIRE(arguments[0] == "run");
  }
}

TEST_CASE("an empty span produces an empty view", "[input][span][edge]") {
  auto const arguments = etcli::borrowed_arguments::from_arguments(std::span<std::string_view const>{});
  REQUIRE(arguments.empty());
  REQUIRE(arguments.size() == 0);
}

TEST_CASE("argument_cursor peeks, advances, and reports remaining", "[input][cursor]") {
  char const*            raw[]     = {"tool", "a", "b", "c"};
  auto const             arguments = etcli::borrowed_arguments::from_process(4, raw);
  etcli::argument_cursor cursor{arguments};

  REQUIRE(cursor.remaining() == 3);
  REQUIRE(cursor.index() == 0);
  REQUIRE_FALSE(cursor.exhausted());

  REQUIRE(cursor.peek() == "a");
  REQUIRE(cursor.peek(1) == std::optional<std::string_view>{"b"});
  REQUIRE(cursor.peek(2) == std::optional<std::string_view>{"c"});
  REQUIRE(cursor.peek(3) == std::nullopt);
  // Peeking does not consume.
  REQUIRE(cursor.remaining() == 3);

  REQUIRE(cursor.advance() == "a");
  REQUIRE(cursor.index() == 1);
  REQUIRE(cursor.remaining() == 2);
  REQUIRE(cursor.peek() == "b");

  REQUIRE(cursor.advance() == "b");
  REQUIRE(cursor.advance() == "c");
  REQUIRE(cursor.exhausted());
  REQUIRE(cursor.remaining() == 0);
  REQUIRE(cursor.try_advance() == std::nullopt);
}

TEST_CASE("a default cursor is safely exhausted", "[input][cursor][edge]") {
  etcli::argument_cursor cursor{};
  REQUIRE(cursor.exhausted());
  REQUIRE(cursor.remaining() == 0);
  REQUIRE(cursor.try_advance() == std::nullopt);
  REQUIRE(cursor.remaining_view().empty());
}

TEST_CASE("remaining_view returns the exact unconsumed tail", "[input][cursor][passthrough]") {
  char const*            raw[]     = {"tool", "a", "b", "c"};
  auto const             arguments = etcli::borrowed_arguments::from_process(4, raw);
  etcli::argument_cursor cursor{arguments};

  (void)cursor.advance(); // consume "a"
  auto const tail = cursor.remaining_view();

  REQUIRE(tail.size() == 2);
  REQUIRE(tail.program_name().empty());
  REQUIRE(tail[0] == "b");
  REQUIRE(tail[1] == "c");
}

TEST_CASE("subview shares backing storage and drops the program name", "[input][subview]") {
  std::array<std::string_view, 3> const span_tokens{"x", "y", "z"};
  auto const arguments = etcli::borrowed_arguments::from_arguments(std::string_view{"tool"}, span_tokens);

  auto const rest = arguments.subview(1);
  REQUIRE(rest.size() == 2);
  REQUIRE(rest.program_name().empty());
  REQUIRE(rest[0] == "y");
  REQUIRE(rest[1] == "z");

  // An offset at or beyond the end yields an empty view.
  REQUIRE(arguments.subview(3).empty());
  REQUIRE(arguments.subview(9).empty());
}

TEST_CASE("token views alias the caller's argv storage without copying", "[input][lifetime]") {
  char const* raw[]     = {"tool", "config", "set"};
  auto const  arguments = etcli::borrowed_arguments::from_process(3, raw);

  // The returned views must point *into* the original C strings, proving no
  // copy was made; equal pointers mean the storage is borrowed, not owned.
  REQUIRE(arguments[0].data() == raw[1]);
  REQUIRE(arguments[1].data() == raw[2]);
  REQUIRE(arguments.program_name().data() == raw[0]);

  etcli::argument_cursor cursor{arguments};
  REQUIRE(cursor.peek().data() == raw[1]);
  REQUIRE(cursor.advance().data() == raw[1]);
  REQUIRE(cursor.peek().data() == raw[2]);
}

TEST_CASE("span-backed token views alias the caller's buffers", "[input][lifetime][span]") {
  std::string_view const                first  = "alpha";
  std::string_view const                second = "beta";
  std::array<std::string_view, 2> const span_tokens{first, second};
  auto const                            arguments = etcli::borrowed_arguments::from_arguments(span_tokens);

  REQUIRE(arguments[0].data() == first.data());
  REQUIRE(arguments[1].data() == second.data());
}
