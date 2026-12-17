# Deriving from a struct

Instead of writing a tree, you can derive one command from a plain struct
with `etcli::cmd_from`. The result is an ordinary `command_tree`, equal to
the tree you would write by hand, so validation, parsing and help work the
same way. `tests/derive.t.cpp` asserts that equality at compile time.

## The struct and its description

From [examples/derived.cpp](../../examples/derived.cpp):

```cpp
struct copy_options {
  bool             verbose_{};
  bool             dry_run_{};
  std::string_view source_{};
  std::string_view destination_{};
};

namespace etcli {
template <>
struct describe<copy_options> {
  static constexpr std::array<field_info, 4> fields{{
      {.name_ = "verbose_", .index_ = 0, .value_ = value_kind_of<bool>()},
      {.name_ = "dry_run_", .index_ = 1, .value_ = value_kind_of<bool>()},
      {.name_     = "source_",
       .index_    = 2,
       .value_    = value_kind_of<std::string_view>(),
       .role_     = field_role::positional,
       .required_ = true},
      {.name_     = "destination_",
       .index_    = 3,
       .value_    = value_kind_of<std::string_view>(),
       .role_     = field_role::positional,
       .required_ = true},
  }};
};
} // namespace etcli

constexpr auto tree = etcli::cmd_from<copy_options>("derived", "Copy one file");
static_assert(etcli::valid(tree));
```

The `describe` specialization lists the fields because the compiler cannot
yet read them by itself. C++26 reflection (P2996) will replace it with a
default; the toolchain does not support reflection yet
([toolchain-parity.md](../toolchain-parity.md)). Everything after the
`describe` block already has its final shape.

## Naming rules

- An option's name is the member name with the trailing `_` dropped and
  inner underscores turned into hyphens: `dry_run_` becomes `--dry-run`.
- A positional's name drops the trailing `_` and keeps inner underscores:
  `input_file_` becomes `<input_file>`.
- Options and positionals are numbered separately, each in field order. In
  the example, `--verbose` is option 0 and `<source>` is positional 0.

A member of type `std::chrono::nanoseconds` derives a `duration` option; the
derived tree equals the hand-written one ([tests/derive.t.cpp](../../tests/derive.t.cpp)).

`field_info` says, per field: `name_`, `index_`, `value_` (use
`value_kind_of<T>()`), `role_` (`option` by default, or `positional`) and
`required_`.

## What derivation does not do

These are facts about the program rather than about a type, so you give them
to `cmd_from` or use the value API:

- The command's name, summary and subcommands are arguments of `cmd_from`.
- `append` and `count` actions, choice sets, the `path` kind, short names,
  aliases, hidden options, deprecated commands and options with their
  `deprecation_` text, `environment_`, `value_name_`, validators and constraint
  groups need the value API
  ([options and positionals](options-and-positionals.md)).
- Derived options have no description, so help lists them without text:

```text
Copy one file

Usage: derived [OPTIONS] <source> <destination>

Arguments:
  source
  destination

Options:
      --verbose
      --dry-run
```

## Getting the struct back

The round trip from struct to tree to parse to struct does not close yet:
`result_from` gives a tuple of the command's fields, not a `copy_options`, and
nothing fills the struct from the parse yet ([parity.md](../parity.md)). The
example fills it by hand:

```cpp
// Fill the struct from the parse by hand. The library does not do this yet
// (docs/parity.md); when it does, this function goes away.
template <typename State>
auto to_options(State const& state) -> copy_options {
  return {
      .verbose_     = state.option_present(root, verbose_opt),
      .dry_run_     = state.option_present(root, dry_run_opt),
      .source_      = state.positional_value(source_pos),
      .destination_ = state.positional_value(destination_pos),
  };
}
```
