# Testing a CLI

Most of what can go wrong with a command line is decided at compile time in
etcli, so much of the testing is too.

## Check the tree

Put `static_assert(etcli::valid(tree));` next to every tree. A duplicate
name, a misplaced positional, a constraint naming an option that does not
exist or a string over capacity then stops the build. For a finer check,
the individual rules are exported too, for example
`etcli::ordered_positionals(tree)` and `etcli::overflowed(tree)`, which has the
narrower `etcli::name_overflowed(tree)` for a name over `max_name_` and
`etcli::text_overflowed(tree)` for prose over `max_text_`.

## Check whole parses at compile time

Parsing is `constexpr`, so a parse can run inside the compiler and be
checked with `static_assert`. From
[tests/required_constraints.t.cpp](../../tests/required_constraints.t.cpp):

```cpp
// Parse a token list against a tree in constant evaluation.
template <auto const& Tree>
consteval auto run(std::span<std::string_view const> tokens) {
  auto const arguments = etcli::borrowed_arguments::from_arguments(tokens);
  return etcli::parse<Tree>(arguments);
}
```

```cpp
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
```

Assert the error's category, not only `failed()`, so an unrelated failure
cannot pass the test.

## Check help text exactly

Rendering is `constexpr` as well, so a test can compare a whole help page
with a string literal. From [tests/render.t.cpp](../../tests/render.t.cpp):

```cpp
// Render into constant-evaluated storage and compare inside the evaluation:
// the buffer is local, so the comparison has to happen before it dies.
template <std::size_t Capacity = 2048>
consteval auto help_is(std::size_t command, std::string_view expected) -> bool {
  std::array<char, Capacity> buffer{};
  etcli::text_sink           sink{buffer};
  etcli::render_help(tree, command, sink);
  return sink.view() == expected;
}
```

Help is part of a program's interface. Comparing the whole page makes any
change to it a deliberate one.

## Run the program

For behaviour that needs the whole program, run it with fixed arguments and
check its output. etcli's own examples do this in ctest. From
[examples/CMakeLists.txt](../../examples/CMakeLists.txt):

```cmake
etcli_example_run(greet.options greet "HELLO, ADA!\nHELLO, ADA!\n$" --name Ada --times 2 --shout)
etcli_example_run(greet.unknown greet "greet: error: unrecognized option '--nmae'" --nmae Ada)
```

`etcli_example_run` adds a test with `PASS_REGULAR_EXPRESSION`, which
decides the result by output alone. That lets one helper check both
successful runs and usage errors.

## Run a whole program

With `etcli.run` the writers are yours, so a test passes ones that keep what
they are given and checks the exit code and both streams. With `constexpr`
handlers and writers over arrays, that check runs inside the compiler
([running a program](running-a-program.md#testing-a-run)).

## In this repository

`ctest --preset debug -L examples` runs the example programs.
[CONTRIBUTING.md](../../CONTRIBUTING.md) lists the other labels and gates:
unit tests, compile-fail fixtures, the installed-package check and the fuzz
corpus.
