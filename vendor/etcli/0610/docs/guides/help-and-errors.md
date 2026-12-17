# Help and errors

etcli renders help, usage lines and parse errors as text. It never allocates
and never prints: each renderer writes into a `text_sink` over a buffer you
own, and you print the result.

## Help

From [examples/greet.cpp](../../examples/greet.cpp):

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

Pass the number of the command to describe. To show help for the command the
user typed, pass `state.command_index()`. `files list --help` prints:

```text
List matching files

Usage: files list [OPTIONS]

Options:
  -i, --include <text>     Pattern to include; repeatable
      --sort <name|size>   Sort order
      --json               Print JSON
      --text               Print plain text

Global options:
  -v, --verbose            More output; repeat for more
      --color, --no-color  Colour the output

Constraints:
  format: at most one of --json, --text
```

A page has the summary, the usage line, the description, then sections for
arguments, options, inherited ("global") options, subcommands and
constraint groups. Hidden options and commands are left out; deprecated ones
are marked `(deprecated)`, with `; use <replacement>` and `; <message>` when the
declaration has them; required options are marked `(required)`. After the
description an option's marks come in this order: `(required)`, the
deprecation, `(default: ...)`, `(env: NAME)`. The layout is
fixed and checked character by character in
[tests/render.t.cpp](../../tests/render.t.cpp).

`render_usage(tree, command, sink)` writes the usage line alone. It shows
` [OPTIONS]` when the command or an ancestor declares a visible option, so a
subcommand with none of its own, whose parent declares some, still shows it.
A negatable option lists its `--no-<name>` spelling after its aliases, and a
boolean option that takes a separate value (`.action_ = set`) shows `<bool>`.
A value shows its kind's placeholder (`<int>`, `<uint>`, `<float>`,
`<duration>`, `<text>`, `<path>`, or the candidates of a choice) unless the
option declares a `value_name_`, which replaces it: `--attach <FILE>`.

The parse answers `--help` and `-h` itself, but does not print anything: it
ends with a help outcome, `state.help_requested()`, and
`state.command_index()` names the command selected up to that token, so
`files list --help` and `files --help list` ask for different pages. The
program renders the page and chooses the exit code
([parsing and results](parsing-and-results.md)), or hands the parse to the
runner, which does both ([running a program](running-a-program.md)).

## Measuring first

A sink over an empty span writes nothing and counts what it would have
written. Render into it to learn the size, then render for real. Both calls
run the same code, so the two cannot disagree. From
[tests/consumer/main.cpp](../../tests/consumer/main.cpp):

```cpp
  etcli::text_sink measure{std::span<char>{}};
  auto const       needed = etcli::render_help(tree, 0, measure).required_;

  std::array<char, 512> page{};
  if (needed > page.size()) {
    std::println("consumer: help needs {} bytes, buffer holds {}", needed, page.size());
    return 1;
  }
```

`render_result` has `required_` (bytes the full text needs) and
`truncated_` (whether the buffer was too small). A truncated render still
writes as much as fits.

## Parse errors

`render_parse_error` turns a failed parse into one line:

```cpp
// Render a parse error into a fixed buffer and print it to stderr.
auto print_error(etcli::parse_error const& error) -> int {
  std::array<char, 256> message{};
  etcli::text_sink      sink{message};
  etcli::render_parse_error(tree, error, sink);
  std::println(std::cerr, "greet: {}", sink.view());
  std::println(std::cerr, "Try 'greet --help'.");
  return exit_usage;
}
```

Messages the examples produce:

```text
greet: error: unrecognized option '--nmae'
files: error: missing required option '--to'
files: error: constraint not satisfied: format: at most one of --json, --text
derived: error: missing required argument <destination>
files: error: unrecognized choice value 'date'; did you mean 'name'?
```

The error itself is data. `parse_error` carries a `category()`
(`unknown_long_option`, `unknown_command`, `missing_option_value`,
`unknown_choice`, `rejected_value`, `missing_required_option`, `constraint_violated` and
others), the command, option or positional it concerns, and the offending
token. An `unknown_choice` error also carries `suggestion_index()`: the index,
among the candidates of the option or positional it names, of the one nearest
to the token within edit distance 2 (the first declared on a tie), or
`etcli::npos`.

An unknown command, long option or short option also carries a suggestion,
`suggestion()`, a `std::string_view`: the visible name or alias within edit
distance 2 of the token, or empty. `render_parse_error` ends the line with
`; did you mean '<x>'?` for it. A long option is compared without its
`=value`, so `--forse=1` suggests `--force`. The candidates of an unknown option
are the options of the selected command and its ancestors, root first, in
declaration order; an unknown short option is offered the first visible short
form, since every one is a single edit away. Hidden options are never
suggested.

```text
error: unrecognized command 'cpoy'; did you mean 'copy'?
error: unrecognized option '--forse=1'; did you mean '--force'?
error: unrecognized short option '-q'; did you mean '-f'?
```

A value that a validator rejects is `rejected_value`, and the line ends with the
validator's own words, after the token it refused (the token is quoted even when
it is empty):

```text
error: invalid value '99999': must be at most 65535
error: invalid value '5000': must be at most 999
```

`message()` on the error is that text. A value that does not convert
is not a parse error; it appears when the typed result is built, and `run`
reports it as `error: invalid value for '--remind'`
([running a program](running-a-program.md)).

A program can render its own messages from the error;
`parse_error_text(category)` gives the standard wording.

## Colour

`render_help` takes a fourth argument, `etcli::render_options`. With
`{.color_ = true}` each section header is bold and each command and option
name cyan (`ESC[1m` and `ESC[36m`, closed by `ESC[0m`). The value placeholder,
descriptions, the usage line and positional names stay plain, and the padding is
computed from the uncoloured text, so with the escape sequences removed the
page is byte for byte the plain one. The default is plain, and
`render_usage` and `render_parse_error` never colour. The runner decides when
to colour help ([running a program](running-a-program.md#colour)).

## Exit codes

The core does not choose exit codes. The parse examples use 0 for help, 2 for a
usage error and 1 for other failures, the convention etcli-zig's runner
follows, and `etcli.run` applies it for you, with codes you can change
([running a program](running-a-program.md)).

## Your own help format

Every field of the tree is public, so a program with a help format of its
own can render it from the tree.
[tests/foreign_renderer.t.cpp](../../tests/foreign_renderer.t.cpp)
reproduces another CLI's help page byte for byte that way.
