# Parsing and results

## Parsing argv

`etcli::parse<tree>` takes borrowed arguments and returns a `parse_state`.
It allocates nothing and throws nothing. From
[examples/greet.cpp](../../examples/greet.cpp):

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

`from_process` keeps `argv[0]` as the program name and parses the rest. To
parse a list you already have, use `borrowed_arguments::from_arguments`
with a span of `std::string_view`, as the tests do.

The state **borrows** the argument strings. Keep `argv`, or the array you
passed, alive as long as you read the state.

`parse` requires a valid tree: it checks `valid(tree)` at compile time itself,
and a tree that breaks any declaration rule does not compile.

A parse reads the line in two passes over the same tokens. The first resolves
the command path: command words and options may stand anywhere before `--`, so
`files -v copy a.txt --force` selects `copy`. The second reads options against
the selected command and its ancestors and assigns the other words to its
positionals ([commands and trees](commands-and-trees.md#selecting-a-command)).
After `--`, every token is a positional. Then required options and constraint
groups are checked. The first error wins, and errors in the syntax rank above
a missing required option: an error met while reading options (including a
`choice` option's value outside its candidates and an option value a validator
rejects), then an unknown command, then a positional error (including a
`choice` positional's value outside its candidates and a positional value a
validator rejects), then a missing required option, then a violated constraint group.

`--help` or `-h`, as a token of its own before `--`, ends the parse with a help
outcome: `help_requested()` is true, `failed()` is false, and
`command_index()` and `path()` name the command selected up to that token. No
later token is read and no postcondition is checked, so `files copy -h --bogus`
is a help request, not an unknown-option error. After `--` they are
positionals, and a token that is an option's separate value is a value. The
names `--help` and `-h` are reserved: declaring an option with either is a
compile error.

## Boolean options

A boolean option with no explicit action is a flag. It accepts `--x`, which
sets `true`; `--x=true` and `--x=false`, which set that value; and, when
`negatable_`, `--no-x`, which sets `false`. Any other text after `=` is an
`unexpected_option_value` error. A separate token is never its value:
`--x true` sets `--x` and leaves `true` as a positional. An option that should
take that separate token says `.action_ = etcli::option_action::set`; help then
shows it as `--x <bool>`.

## Reading results

Results are read by number: the command's pre-order index and the option's or
positional's index within its command
([commands and trees](commands-and-trees.md)).

| Call | Returns |
|---|---|
| `state.command_index()` | the matched command |
| `state.option_present(command, option)` | whether the option appeared |
| `state.option_count(command, option)` | how many times |
| `state.option_value(command, option, n = 0)` | the raw text of the n-th occurrence |
| `state.positional_present(index)` | whether the matched command's positional got a value |
| `state.positional_count(index)` | how many values (for a variadic one) |
| `state.positional_value(index, n = 0)` | the n-th value |

For an **inherited** option, pass the number of the command that declares
it. From [examples/files.cpp](../../examples/files.cpp):

```cpp
  // An inherited option is read with the index of the command that declares
  // it (the root), whichever subcommand matched.
  result.verbosity_ = state.option_count(root_cmd, verbose_opt);
```

A variadic positional:

```cpp
  for (std::size_t index = 0; index < state.positional_count(source_pos); ++index) {
    std::println("  source: {}", state.positional_value(source_pos, index));
  }
```

## Typed results

`etcli::result_from<tree, command>(state, storage)` builds the typed result of
a command from a finished parse. It applies each option's action and each
positional's value kind to what was read, and returns a `command_result`: a
`std::tuple` of the command's options, then its positionals, in declaration
order. The field of an option is at the option's index. From
[examples/greet.cpp](../../examples/greet.cpp):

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

`command` is the matched command or one of its ancestors. An ancestor's result
holds the options the matched command inherits; its positionals are absent,
because positionals are not inherited. The parse must not have failed. The call
returns `std::expected`: the first failure, options before positionals, says
which option or positional (`option_index_` or `positional_index_`), the token
that failed and why. It allocates nothing and is `constexpr`, so a whole result
can be built in a `static_assert`, as [tests/results.t.cpp](../../tests/results.t.cpp)
does.

| Field | Type |
|---|---|
| a `boolean`, `set_true` or `set_false` option | `bool` |
| a `signed_integer` option or positional | `std::int64_t` |
| an `unsigned_integer` option or positional | `std::uint64_t` |
| a `floating` option or positional | `double` |
| a `duration` option or positional | `std::chrono::nanoseconds` |
| a `text` option or positional | `std::string_view`, borrowed from argv |
| a `path` option or positional | `std::string_view`, borrowed from argv |
| a `choice` option or positional | `etcli::choice_value` |
| a `count` option | `std::uint64_t` |
| an `append` option, or a variadic positional | `std::span` of the type above, over your storage |

An absent option or positional holds its declared `default_value_` converted
by its kind, or the type's default (`false`, `0`, empty) when it declares none.
A default is not an occurrence: the option stays absent for `option_present`,
and it satisfies neither `required_` nor a constraint group.

The spans of the repeated fields point into a `result_storage`, which you
declare and keep alive for as long as you read the result. An `append` option
holds up to the storage's third template argument of values (32 by default); more
is a `capacity_exceeded` error, never a truncation. A variadic positional's
storage is as large as its `maximum_count_`, so it cannot overflow:

```cpp
  etcli::result_storage<tree, copy> owned{};
  auto const                        result = etcli::result_from<tree, copy>(state, owned);
```

Floating values convert at run time only: the pinned standard library cannot
parse a `double` in a constant expression, so a result with a `floating` field
cannot be built in a `static_assert`.

## Converting values

`etcli::apply_option_action<tree, command, option>` is what `result_from` calls
for one option: it applies the option's action to its occurrences and
converts each value to the declared kind. `etcli::apply_positional<tree,
command, positional>` does the same for a positional's tokens. Both return
`std::expected`: the error says whether a value failed to convert or did not
fit. Call them when you want one value, or the `present()` and `count()` of an
option, instead of the whole result.

An `append` option writes into storage you supply. More occurrences than the
storage holds is an error, never a truncation:

```cpp
  // Repeated values are written into storage the caller owns.
  std::array<std::string_view, 8> include_storage{};
  auto const includes = etcli::apply_option_action<tree, list_cmd, include_opt>(state.options().occurrences(), include_storage);
  if (!includes) {
    std::println(std::cerr, "files: at most {} --include patterns", include_storage.size());
    return exit_usage;
  }
```

A choice converts to the index of its candidate; `choice_name` gives back
the spelling:

```cpp
  // The parse has already checked the value against the candidates (`--sort date`
  // never gets here), so converting it cannot fail; it yields the index of the
  // declared candidate.
  auto const sort = etcli::apply_option_action<tree, list_cmd, sort_opt>(state.options().occurrences());
  if (!sort) {
    return exit_usage;
  }
  constexpr auto const&  sort_choices = tree.nodes_[list_cmd].options_[sort_opt].completion_;
  std::string_view const order        = sort->present() ? etcli::choice_name(sort->value(), sort_choices) : "name";
```

The single-value converters (`convert_boolean`, `convert_signed_integer`,
`convert_unsigned_integer`, `convert_floating`, `convert_duration`,
`convert_text`, `convert_path`, `convert_choice`) are exported too, for values
you read yourself.

## Handlers and dispatch

The second module, `etcli.run`, attaches handlers to commands and calls the
matched one ([running a program](running-a-program.md)). A program that stays
on the core switches on the matched command itself:

```cpp
  // The program switches on the index of the matched command; `etcli.run`
  // does this with handlers. An alias selects the same index.
  auto const global = read_globals(state);
  switch (state.command_index()) {
  case copy_cmd:
    return run_copy(state, global);
  case list_cmd:
    return run_list(state, global);
  default:
    return print_help(root_cmd);
  }
```
