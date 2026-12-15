# Quickstart

A first command-line program with etcli in a few minutes. Every snippet on
this page is copied from a file the test suite builds and runs.

## Requirements

- LLVM clang 23 with its own libc++. Verified with Homebrew's `llvm` on
  macOS on Apple Silicon ([toolchain-parity.md](toolchain-parity.md)).
- CMake 4.5 or newer, and Ninja. Ninja is the only generator that scans C++
  module dependencies.
- C++26 with `import std;`.

etcli is three C++ modules: the core, `etcli` (target `etcli::etcli`), `etcli.run`
(target `etcli::run`), which runs a program, and `etcli.generate` (target
`etcli::generate`), which writes completion scripts, man pages and a schema; this
page uses the core.
There are no headers to include.

## Add etcli to a project

Build etcli from source inside your project with
[CPM](https://github.com/cpm-cmake/CPM.cmake) or `add_subdirectory`. Pin a
commit or a release tag. etcli's own tests and examples are not built when it
is consumed this way.

```cmake
CPMAddPackage(NAME etcli GITHUB_REPOSITORY locusipse/etcli-cpp GIT_TAG <commit-or-tag>)
```

Or install etcli and find it as a package. The installed package ships the
module interface units, and your build compiles them. This is the setup the
`consumer_check` test builds on every run
([tests/consumer/CMakeLists.txt](../tests/consumer/CMakeLists.txt)), which
imports all three modules and so links `etcli::run` and `etcli::generate` as well; a program that uses
only the core links `etcli::etcli` alone:

```cmake
cmake_minimum_required(VERSION 4.5)

project(etcli_consumer LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 26)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_SCAN_FOR_MODULES ON)

find_package(etcli REQUIRED)

add_executable(etcli_consumer main.cpp)
set_target_properties(etcli_consumer PROPERTIES CXX_STANDARD 26 CXX_MODULE_STD ON)
target_link_libraries(etcli_consumer PRIVATE etcli::etcli etcli::run etcli::generate)
```

Either way, configure with the compiler flags that select LLVM's libc++.
etcli's [CMakePresets.json](../CMakePresets.json) shows the full set for
Homebrew LLVM.

## Declare the command

A program declares its arguments as a tree. The tree is a `constexpr` value,
and `etcli::valid` checks it at compile time. From
[examples/greet.cpp](../examples/greet.cpp):

```cpp
constexpr auto tree = etcli::cmd({
    .name_    = "greet",
    .summary_ = "Print a greeting",
    .options_ = etcli::options(etcli::opt({.long_name_     = "--name",
                                           .short_name_    = 'n',
                                           .description_   = "Who to greet",
                                           .value_         = etcli::value_kind::text,
                                           .action_        = etcli::option_action::set,
                                           .default_value_ = "world"}),
                               etcli::opt({.long_name_     = "--times",
                                           .short_name_    = 't',
                                           .description_   = "How many times",
                                           .value_         = etcli::value_kind::signed_integer,
                                           .action_        = etcli::option_action::set,
                                           .default_value_ = "1"}),
                               etcli::opt({.long_name_ = "--shout", .description_ = "Use capital letters"})),
});

static_assert(etcli::valid(tree));
```

An option that names no action gets the one its kind implies: a boolean option
like `--shout` is a flag (`--shout`, `--shout=true`, `--shout=false`), and every
other kind takes a value. `--help` and `-h` are not declared: the parse
recognizes them itself, and the names are reserved.

## Parse and answer

`parse` reads the arguments into a state that allocates nothing. It checks
`valid(tree)` at compile time itself, so a tree that breaks a rule does not
build. Check whether help was asked for first, then for a parse error:

```cpp
  auto const arguments = etcli::borrowed_arguments::from_process(argc, argv);
  auto const state     = etcli::parse<tree>(arguments);

  // `--help` and `-h` are the parse's own: it stops there with a help outcome
  // (nothing after the token is read, so a later error does not hide it) and the
  // program renders the page.
  if (state.help_requested()) {
    return print_help(state.command_index());
  }
  if (state.failed()) {
    return print_error(state.error());
  }
```

Help and error messages are written into buffers you own:

```cpp
// Render help for one command into a fixed buffer and print it.
auto print_help(std::size_t command) -> int {
  std::array<char, 1024> page{};
  etcli::text_sink       sink{page};
  if (etcli::render_help(tree, command, sink).truncated_) {
    std::println(std::cerr, "greet: help text does not fit in {} bytes", page.size());
    return 1;
  }
  std::print("{}", sink.view());
  return 0;
}
```

`greet --help` prints:

```text
Print a greeting

Usage: greet [OPTIONS]

Options:
  -n, --name <text>  Who to greet (default: world)
  -t, --times <int>  How many times (default: 1)
      --shout        Use capital letters
```

## Read the values

`result_from` turns the parse into the command's typed result, a tuple of its
options in declaration order, so an option's field sits at the option's index.
It applies each option's action, converts each value to its declared kind and
fills in the declared defaults, so `--name` is `"world"` when it was not given:

```cpp
  // `result_from` applies every option's action, converts each value to its
  // declared kind and fills in the declared defaults. The result is a tuple of
  // the command's options in declaration order: a `std::string_view` for
  // `--name` and a `std::int64_t` for `--times`, whether or not they were given.
  etcli::result_storage<tree, root> storage{};
  auto const                        result = etcli::result_from<tree, root>(state, storage);
  if (!result) {
    // Only `--times` can fail to convert.
    std::println(std::cerr, "greet: --times needs a whole number");
    return exit_usage;
  }
  std::string_view const name  = std::get<name_opt>(*result);
  std::int64_t const     count = std::get<times_opt>(*result);
  bool const             shout = std::get<shout_opt>(*result);
```

An option with the action `append` and a variadic positional are a
`std::span` over storage you own, which is what the `result_storage` is for;
`greet` has none. To have handlers called, help and errors written and an exit
code returned for you, use the second module, `etcli.run`
([running a program](guides/running-a-program.md)). To write completion scripts,
man pages and a schema from the same tree, use the third, `etcli.generate`
([generating outputs](guides/generating-outputs.md)).

## Next

- [examples/files.cpp](../examples/files.cpp): subcommands, aliases,
  inherited options and the rest of the option vocabulary.
- [examples/derived.cpp](../examples/derived.cpp): a tree derived from a
  struct.
- [examples/notes.cpp](../examples/notes.cpp): handlers, exit codes,
  `--version`, colour and deprecation warnings through `etcli.run`, a
  deprecated command and option with their replacement, a hidden command, an
  option filled from the environment (`NOTES_TAG`), a "did you mean" for a
  mistyped command, a `duration` option, a `path` option with a value name
  (`--attach <FILE>`) and a validator on a positional.
- [examples/pack.cpp](../examples/pack.cpp): completion scripts, man pages and a
  schema as constants, a hidden command that writes them, and a dynamic
  completion provider through `etcli.generate`.
- [The guides](guides/README.md), one topic each.
