# Options and positionals

An option is named (`--name`, `-n`). A positional is placed. Both are
declared on a command and accepted by it; options are also accepted by every
descendant command ([commands and trees](commands-and-trees.md)).

## Options

Declare an option with `etcli::opt` and list them with `etcli::options`.
From [examples/greet.cpp](../../examples/greet.cpp):

```cpp
                               etcli::opt({.long_name_     = "--times",
                                           .short_name_    = 't',
                                           .description_   = "How many times",
                                           .value_         = etcli::value_kind::signed_integer,
                                           .action_        = etcli::option_action::set,
                                           .default_value_ = "1"}),
```

| Field | Meaning |
|---|---|
| `long_name_` | Required. `--` then a letter, then letters, digits, `-` or `_`. |
| `short_name_` | Optional single letter. |
| `description_` | One line for help. |
| `value_` | The value kind; see below. |
| `action_` | What an occurrence does; see below. Left out, it is `set_true` for a `boolean` option and `set` for every other kind. |
| `visibility_` | `visible` (default), `hidden` (parsed, left out of help) or `deprecated` (help marks it, and `etcli.run` warns on stderr before the handler: [deprecation warnings](running-a-program.md#deprecation-warnings)). |
| `deprecation_` | The replacement and message shown with a `deprecated` option and in `run`'s warning: `etcli::deprecation{.replacement_ = "--new"}`. Text on an option that is not `deprecated` is a compile error. |
| `required_` | The parse fails when the option is missing. |
| `negatable_` | Also accept `--no-<name>`; help shows it. |
| `default_value_` | The value of the option when it is absent, as text; see below. |
| `environment_` | The name of an environment variable `etcli::run` falls back to when the command line leaves the option out; help shows `(env: NAME)`; see [the environment fallback](#the-environment-fallback). |
| `value_name_` | What help calls the value in place of its kind's placeholder: `.value_name_ = "FILE"` shows `<FILE>`. Parsing is unchanged. See [naming a value](#naming-a-value). |
| `validator_` | A constant function of a value's text that the parse runs on each value. See [validators](#validators). |
| `aliases_` | Other long names: `etcli::option_aliases("--overwrite")`. |
| `completion_` | Completion metadata; see below. |

The parser accepts `--name value`, `--name=value`, `-n value`, `-nvalue`,
bundles of short flags (`-vf`) and `--` to end options. Options may stand
anywhere before `--`, among the command words and the positionals
([commands and trees](commands-and-trees.md#selecting-a-command)). `--help` and
`-h` are the parse's own and cannot be declared
([help and errors](help-and-errors.md)).

### Value kinds

| `value_kind` | Converts to | Help shows |
|---|---|---|
| `boolean` | `bool` | nothing (a flag), or `<bool>` when the action is `set` |
| `signed_integer` | `std::int64_t` | `<int>` |
| `unsigned_integer` | `std::uint64_t` | `<uint>` |
| `floating` | `double` | `<float>` |
| `duration` | `std::chrono::nanoseconds` | `<duration>` |
| `text` | `std::string_view` (borrowed from argv) | `<text>` |
| `path` | `std::string_view` (borrowed from argv) | `<path>` |
| `choice` | `etcli::choice_value` (index of the candidate) | `<a\|b>` |

The parser stores the raw text. Conversion happens when you call
`result_from` or `apply_option_action`
([parsing and results](parsing-and-results.md)).

A `duration` is a number with an optional unit: `500ms`, `10m`, `1h`, or a bare
number of seconds (`7`). The units are `ns`, `us`, `ms`, `s`, `m` and `h`, in
lower case, and blanks are allowed between the number and the unit and after
the unit (`3 s`). A fraction (`1.5h`), a sign and a compound value (`1h30m`)
are not durations. A value beyond what `std::chrono::nanoseconds` holds
(about 292 years) fails with `out_of_range`; every other malformed value fails
with `invalid`. A `path` is text kept as it is, the empty text included, and
never checked against the file system; it differs from `text` in its help
placeholder and its completion, which is `file_completion()` unless the option
declares another. The completion scripts and the schema read it
([generating outputs](generating-outputs.md)). From
[examples/notes.cpp](../../examples/notes.cpp):

```cpp
                etcli::opt({.long_name_ = "--remind", .description_ = "Remind me after", .value_ = etcli::value_kind::duration}),
                etcli::opt({.long_name_   = "--attach",
                            .description_ = "Attach a file",
                            .value_       = etcli::value_kind::path,
                            .value_name_  = "FILE"})),
```

A struct member of type `std::chrono::nanoseconds` derives a `duration` option
([deriving from a struct](deriving-from-a-struct.md)); `path` is not derived.

### Naming a value

Help writes `<text>` or `<uint>` after an option that takes a value.
`value_name_` replaces that with a word that tells the reader what the value is:
`--attach <FILE>`. It may hold ASCII letters, digits, `_` and `-`, and only an
option that takes a value (`set` or `append`) and is not a `choice` may declare
one: a flag has no value to name, and a choice already shows its candidates. A
name that breaks either rule is a compile error (`coherent_value_names`).
Parsing is unchanged. etcli-zig's help does not show a value name, only its man
pages do; etcli-cpp's help writes a placeholder for every value, so it shows
the name there ([parity.md](../parity.md)).

### Validators

A validator checks a value's text and gives a reason to refuse it. It is a
pointer to a `constexpr` function
`auto (std::string_view) noexcept -> std::optional<std::string_view>`
(`etcli::validator`): `std::nullopt` accepts the value, a message rejects it,
and the message must outlive the parse, as a string literal does. From
[examples/notes.cpp](../../examples/notes.cpp):

```cpp
// A validator is a constant function of a value's text: `nullopt` accepts it, a
// message rejects it. It runs as the parse reads the value, before conversion, so
// it judges only what it understands and leaves the rest (`many` is no number,
// and the conversion says so later).
constexpr auto note_number(std::string_view text) noexcept -> std::optional<std::string_view> {
  auto const number = etcli::convert_unsigned_integer(text);
  if (number && *number > 999) {
    return "must be at most 999";
  }
  return std::nullopt;
}
```

Attach it with `.validator_ = note_number` on an option that takes a value or
on a positional:

```cpp
            .positionals_ = etcli::positionals(etcli::pos({.name_        = "number",
                                                           .description_ = "The note's number",
                                                           .value_       = etcli::value_kind::unsigned_integer,
                                                           .validator_   = note_number})),
```

The parse calls it on each value as it reads it: after the `choice` check, so a
value that is not a candidate never reaches it, and before any conversion, so
it sees the text as typed (`3 s`, not a number of nanoseconds). Every
occurrence of an `append` option and every token of a variadic positional is
passed to it, and so is a value that the environment fallback inserts. A
rejection fails the parse with `rejected_value`, whose `message()` is the
validator's text, and `render_parse_error` writes
`error: invalid value '99999': must be at most 65535`. Under `etcli::run` that
line goes to stderr, no handler runs and the code is 2. A default is never
passed to a validator at parse time: a default its validator rejects is a
compile error, so the check happens where the default is declared.

A validator is a constant function of the text alone, which is what keeps the
tree a constant that is a template argument, keeps the parse constant-evaluable
(a tree with validators is still parsed whole in a `static_assert`) and lets a
bad default fail to compile. A check that needs the file system or the network
belongs in the handler. The function pointer type cannot say `constexpr`, so
nothing stops you from passing a function that is not; such a function is
outside the contract, and it fails to compile where constant evaluation reaches
it (a declared default it must check, a `static_assert`ed parse). A captureless lambda converts to the
pointer and can be written where the validator is declared, and the tree that
holds it is still a template argument. From
[tests/validators.t.cpp](../../tests/validators.t.cpp):

```cpp
                                             .validator_ = [](std::string_view text) noexcept -> std::optional<std::string_view> {
                                               return text.size() <= 3 ? std::nullopt
                                                                       : std::optional<std::string_view>{"too long"};
                                             }})),
```

A validator on an option that takes no value (`count`, `set_true`, `set_false`)
is a compile error (`coherent_validators`). Validators are not derived.

### Actions

| `option_action` | An occurrence… | Read with |
|---|---|---|
| `set` | stores its value; the last one wins | `apply_option_action(...)->value()` |
| `append` | adds its value to caller-owned storage | `->values()` |
| `count` | adds one (`-vvv` is 3) | `option_count(...)` or `->count()` |
| `set_true` | sets `true`, or the value of `=true` or `=false` | `option_present(...)` or `->value()` |
| `set_false` | sets `false` | `->value()` |

`count`, `set_true` and `set_false` take no value. `set_true` is what a boolean
option without an action gets, so `opt({.long_name_ = "--shout"})` is a flag:
`--shout`, `--shout=true` and `--shout=false`. A separate token is not its
value, so `--shout true` leaves `true` as a positional. To take it as a value,
say `.action_ = etcli::option_action::set`. The examples in
[examples/files.cpp](../../examples/files.cpp) show each one. A repeatable
option:

```cpp
                                           etcli::opt({.long_name_   = "--include",
                                                       .short_name_  = 'i',
                                                       .description_ = "Pattern to include; repeatable",
                                                       .value_       = etcli::value_kind::text,
                                                       .action_      = etcli::option_action::append}),
```

A count option:

```cpp
                                   etcli::opt({.long_name_   = "--verbose",
                                               .short_name_  = 'v',
                                               .description_ = "More output; repeat for more",
                                               .value_       = etcli::value_kind::boolean,
                                               .action_      = etcli::option_action::count}),
```

### Defaults

`default_value_` is the option's value when it does not appear. It is text,
converted by `value_`, so `.default_value_ = "3"` on a `signed_integer` option
gives `std::int64_t{3}` in the typed result, and help shows it as
`(default: 3)`. `greet`'s `--name` and `--times` declare one:

```cpp
                               etcli::opt({.long_name_     = "--name",
                                           .short_name_    = 'n',
                                           .description_   = "Who to greet",
                                           .value_         = etcli::value_kind::text,
                                           .action_        = etcli::option_action::set,
                                           .default_value_ = "world"}),
```

A default that does not convert (`"many"` for an integer) or names no
candidate of a `choice` is a compile error. A default is not an occurrence: the
option is still absent for `option_present`, and it satisfies neither
`required_` nor a constraint group. The actions that determine their own value
take none: `count` and `set_false` never, and `set_true` only as `"true"`
on a negatable option, so a flag can be on by default and `--no-<name>` turns it
off:

```cpp
        etcli::opt({.long_name_     = "--color",
                    .description_   = "Colour the output",
                    .value_         = etcli::value_kind::boolean,
                    .action_        = etcli::option_action::set_true,
                    .negatable_     = true,
                    .default_value_ = "true"}),
```

For an `append` option the default is the one value stored when none is given.

### Negation

With `negatable_ = true`, a boolean `set` or `set_true` option also accepts
`--no-<name>`, which sets `false`. The last occurrence wins:

```cpp
                                   etcli::opt({.long_name_   = "--color",
                                               .description_ = "Colour the output",
                                               .value_       = etcli::value_kind::boolean,
                                               .action_      = etcli::option_action::set_true,
                                               .negatable_   = true})),
```

Help lists the spelling after the option's aliases (`--color, --no-color`).
`--no-<name>` takes no value (`--no-color=x` is an error). Only a negatable
option accepts or reserves it: `--no-verbose` is an unknown option when
`--verbose` is not negatable, and an option you declare as `--no-verbose`
beside it is an ordinary option.

### Choices

A `choice` option takes its candidates from `etcli::choice_completion`, which
also renders them in help. A candidate may hold only ASCII letters, digits and
`- _ . / @ % + , =`, because a completion script embeds it in a word the shell
expands; a value outside that set, such as one with a space, fails
`etcli::valid` (the same rule holds for `static_completion`):

```cpp
                                           etcli::opt({.long_name_   = "--sort",
                                                       .description_ = "Sort order",
                                                       .value_       = etcli::value_kind::choice,
                                                       .action_      = etcli::option_action::set,
                                                       .completion_  = etcli::choice_completion("name", "size")}),
```

The parser checks membership as it reads the value, for options and for
positionals. A value that is not exactly one candidate fails with
`unknown_choice`, and the error carries the candidate within edit distance 2 of
the value, nearest first, as a suggestion. Run `files list --sort date` to see
it: `error: unrecognized choice value 'date'; did you mean 'name'?`.

### Required options

`required_ = true` makes the parse fail with `missing_required_option` when
the option is absent. An inherited required option is owed by every
descendant command.

### The environment fallback

`environment_` names a variable, `FOO_BAR`: a letter or `_`, then letters,
digits or `_`. It is not allowed on a `count` or `set_false` option, since no
value could say what they mean. `parse` and `dispatch` never read the
environment. `etcli::run` does, through the lookup in `run_options`, and
`etcli::with_environment` does it for a program that wants the augmented
arguments itself ([running a program](running-a-program.md#the-environment-fallback)).
Help marks the option after its description, required and default marks:

```text
  -c, --config <text>  Config file (env: TOOL_CONFIG)
```

From [tests/command_lifecycle.t.cpp](../../tests/command_lifecycle.t.cpp):

```cpp
                       etcli::opt({.long_name_   = "--config",
                                   .short_name_  = 'c',
                                   .description_ = "Config file",
                                   .value_       = etcli::value_kind::text,
                                   .action_      = etcli::option_action::set,
                                   .environment_ = "TOOL_CONFIG"}),
```

## Constraint groups

A command can limit how its options combine:

```cpp
            .constraints_ = etcli::constraints(etcli::constraint({.kind_    = etcli::constraint_kind::mutual_exclusion,
                                                                  .name_    = "format",
                                                                  .members_ = etcli::members("--json", "--text")})),
```

| `constraint_kind` | Holds when |
|---|---|
| `mutual_exclusion` | at most one member is present |
| `at_least_one` | at least one member is present |
| `exactly_one` | exactly one member is present |

Members are canonical long names of options visible at that command,
inherited ones included. A violated group fails the parse with
`constraint_violated`, and help lists the group under "Constraints".

## Positionals

Declare positionals with `etcli::pos` and list them with
`etcli::positionals`. From [examples/files.cpp](../../examples/files.cpp):

```cpp
            .positionals_ = etcli::positionals(etcli::pos({.name_          = "source",
                                                           .description_   = "Files to copy",
                                                           .value_         = etcli::value_kind::text,
                                                           .required_      = true,
                                                           .maximum_count_ = 8,
                                                           .completion_    = etcli::file_completion()})),
```

| Field | Meaning |
|---|---|
| `name_` | Shown in usage as `<name>`. |
| `required_` | Required positionals must come before optional ones. |
| `maximum_count_` | More than 1 makes it variadic; only the last positional may be. |
| `value_` | The value kind, as for an option: `result_from` and `apply_positional` convert each token by it. A token that does not convert is a `conversion_failed` error with the token's index. |
| `default_value_` | The value when no token fills the positional, as text. Only an optional, single-valued positional may declare one. Help shows it as `(default: <text>)`. |
| `validator_` | A validator, as for an option, called on each token the positional takes ([validators](#validators)). |

Positionals are local to their command; they are not inherited.

## Completion metadata

`completion_` records how a shell could complete a value:
`choice_completion`, `static_completion`, `file_completion`,
`directory_completion` or `dynamic_completion("provider")`. etcli stores and
validates it, and help uses the choices. The candidates of `choice_completion`
and `static_completion` may hold only ASCII letters, digits and
`- _ . / @ % + , =`; any other character fails `etcli::valid`, so that a
completion script can carry them. A `path` argument that declares none
carries `file_completion()`. The completion scripts, man pages and schema of
`etcli.generate` read it, and a `dynamic` provider is answered by the program
([generating outputs](generating-outputs.md)).
