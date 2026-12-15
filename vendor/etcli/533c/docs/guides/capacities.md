# Capacities

A tree has no heap storage. Every string and list in it has a fixed maximum
size, set by a `capacities` profile. The default profile is small; a larger
CLI raises it.

## The default profile

| Field | Default | Bounds |
|---|---|---|
| `max_text_` | 32 | bytes in any name, summary or description, in a deprecation's `replacement_` and `message_`, and in an `environment_` variable name |
| `max_aliases_` | 4 | aliases on one command or option |
| `max_candidates_` | 8 | completion candidates or choices on one argument |
| `max_options_` | 8 | options declared on one command |
| `max_positionals_` | 4 | positionals declared on one command |
| `max_group_members_` | 8 | members of one constraint group |
| `max_constraints_` | 4 | constraint groups on one command |
| `max_children_` | 8 | direct subcommands of one command |
| `max_nodes_` | 32 | commands in the whole tree |

The 32-byte text limit is the one programs meet first: a summary like "Mark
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

## Exceeding a bound

Nothing is truncated silently. A string that is too long is stored with an
overflow mark, and `etcli::valid` rejects the tree, so the usual
`static_assert(etcli::valid(tree))` stops the build. From
[tests/compile_fail/declaration_text_overflow.cpp](../../tests/compile_fail/declaration_text_overflow.cpp),
a fixture that must not compile:

```cpp
constexpr etcli::capacities tiny{.max_text_ = 4};
constexpr auto invalid_tree = etcli::cmd<tiny>({.name_ = "toolongname", .summary_ = "x"});

static_assert(!etcli::overflowed(invalid_tree), "etcli declaration: text exceeds max_text");
```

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
