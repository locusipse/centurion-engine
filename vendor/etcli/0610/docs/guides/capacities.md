# Capacities

A tree has no heap storage. Every string and list in it has a fixed maximum
size, set by a `capacities` profile. The default profile is small; a larger
CLI raises it.

Two bounds cover the strings: `max_name_` for names and values, and
`max_text_` for prose. A long help text then does not widen every name in the
tree.

## The default profile

| Field | Default | Bounds |
|---|---|---|
| `max_name_` | 32 | bytes in a name or a value: a command, option, positional or constraint-group name, an alias, a `value_name_`, an `environment_` variable name, a default value, a completion provider or candidate, a constraint-group member, a deprecation's `replacement_`, and the generated `--no-<name>` of a negatable option |
| `max_text_` | 32 | bytes in prose: a command's `summary_` and `description_`, an option's or positional's `description_`, and a deprecation's `message_` |
| `max_aliases_` | 4 | aliases on one command or option |
| `max_candidates_` | 8 | completion candidates or choices on one argument |
| `max_options_` | 8 | options declared on one command |
| `max_positionals_` | 4 | positionals declared on one command |
| `max_group_members_` | 8 | members of one constraint group |
| `max_constraints_` | 4 | constraint groups on one command |
| `max_children_` | 8 | direct subcommands of one command |
| `max_nodes_` | 32 | commands in the whole tree |

The 32-byte `max_text_` limit is the one programs meet first: a summary like "Mark
a task as done (single-arg form)" does not fit.

## Raising the bounds

Define a profile and bind it once with `declaration_profile`, so every
helper uses it. From
[tests/foreign_renderer.t.cpp](../../tests/foreign_renderer.t.cpp):

```cpp
constexpr etcli::capacities planar_caps{
    .max_text_    = 96,
    .max_options_ = 16,
};

using planar_cli = etcli::declaration_profile<planar_caps>;
```

Then build the tree with `planar_cli::cmd`, `planar_cli::opt`,
`planar_cli::options` and so on. Fields you do not set keep their defaults.
A tree built with a profile is a different type
(`etcli::command_tree<planar_caps>`) but parses and renders the same way.

Larger bounds make the tree, and so the program's read-only data, larger.
Every name takes `max_name_` bytes and every summary or description takes
`max_text_` bytes, whatever the string holds, so raise only the bound that
overflowed. A profile of short names and long help takes less storage than one
that raises both: a `command_tree` with `.max_name_ = 32, .max_text_ = 96` is
smaller than one with both set to 96, and
[tests/declaration.t.cpp](../../tests/declaration.t.cpp) asserts it.

### Upgrading from 0.1

Before 0.2, `max_text_` bounded every string. A profile that raised it to fit a
long name or default now fails to compile until it also sets `max_name_`:
raise `max_name_` for the names, and lower `max_text_` back if only the help
needed it.

## Exceeding a bound

Nothing is truncated silently. A string that is too long is stored with an
overflow mark, and `etcli::valid` rejects the tree, so the usual
`static_assert(etcli::valid(tree))` stops the build. `etcli::name_overflowed`
and `etcli::text_overflowed` say which bound was exceeded, and
`etcli::overflowed` is true for either. From
[tests/compile_fail/declaration_name_overflow.cpp](../../tests/compile_fail/declaration_name_overflow.cpp),
a fixture that must not compile:

```cpp
constexpr etcli::capacities tiny{.max_name_ = 4};
constexpr auto invalid_tree = etcli::cmd<tiny>({.name_ = "toolongname", .summary_ = "x"});

static_assert(!etcli::name_overflowed(invalid_tree), "etcli declaration: name exceeds max_name");
```

[tests/compile_fail/declaration_text_overflow.cpp](../../tests/compile_fail/declaration_text_overflow.cpp)
does the same for a summary over `max_text_`
(`etcli declaration: text exceeds max_text`). A negatable option's generated
`--no-<name>` counts against `max_name_`, and one that does not fit reports
`etcli declaration: negation exceeds max_name`.

Too many entries in a list (options, aliases, children) fails at compile
time in the helper that builds the list, with a message such as
`etcli declaration: too many options`.

## Parse-time bounds

The parse state has bounds too: how many option occurrences and positional
values it records. They are template parameters of `parse` with defaults
(`default_max_occurrences` and `default_max_positional_occurrences`, both
32). More than that fails the parse with `capacity_exceeded`, never a
dropped value. Raise them with
`etcli::parse<tree, depth, max_options, max_positionals>(arguments)` if a
program accepts long lists.
