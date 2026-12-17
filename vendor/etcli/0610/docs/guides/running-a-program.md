# Running a program

`import etcli;` parses and renders and leaves everything else to `main`.
`import etcli.run;` is a second module that does that part: it attaches
handlers to commands, writes help and errors, warns about deprecated commands
and options, fills options from the environment, colours help for a terminal
and returns the exit code. A program that renders
its own output keeps to `etcli::etcli` and never links it.

```cmake
target_link_libraries(app PRIVATE etcli::etcli etcli::run)
```

`etcli::run` links `etcli::etcli`, and `import etcli.run;` goes beside
`import etcli;`. The runner reaches the process only through what you pass
it: two writers, whether stdout is a terminal, and a lookup for `NO_COLOR` and
for the environment fallback. It calls no `isatty` or `getenv`, owns no stream, never exits and allocates
nothing. That is what lets a whole run be tested over strings or checked in a
`static_assert`.

The complete program below is [examples/notes.cpp](../../examples/notes.cpp).

## Handlers

A handler is a callable that takes the invocation of its command and returns
`etcli::handler_result`, which is `std::expected<void, etcli::handler_failure>`.
`call.result()` is the command's own typed result, as `result_from` builds it
([parsing and results](parsing-and-results.md)); `call.result<0>()` is an
ancestor's, here the root's, which holds the options the command inherits;
`call.state()` is the parse.

```cpp
// A handler takes its command's invocation: `result()` is the command's own
// typed result, in declaration order (options, then positionals), and
// `result<0>()` the root's, the options `add` inherits.
auto add_note(etcli::invocation<tree, add_command> const& call) -> etcli::handler_result {
  auto const tags    = std::get<0>(call.result());
  auto const remind  = std::get<1>(call.result());
  auto const attach  = std::get<2>(call.result());
  auto const text    = std::get<3>(call.result());
  auto const verbose = std::get<0>(call.result<root_command>());
  std::print("added: {}", text);
  for (auto const tag : tags) {
    std::print(" #{}", tag);
  }
  std::println("{}", verbose > 0 ? " (verbose)" : "");
  // A duration is a `std::chrono::nanoseconds`, so it converts with no ceremony.
  if (remind > std::chrono::nanoseconds::zero()) {
    std::println("  remind in {}s", std::chrono::duration_cast<std::chrono::seconds>(remind).count());
  }
  if (!attach.empty()) {
    std::println("  attached {}", attach);
  }
  return {};
}
```

The runner builds the result in storage of its own, sized from the tree, so
the spans and views a handler reads are valid during the call and no longer.
A handler that fails returns the failure as a value:

```cpp
// A failure is a value: a name and, here, a message. The runner writes
// `error: no_such_note: no note has that number` to stderr and returns 1.
auto remove_note(etcli::invocation<tree, remove_command> const& call) -> etcli::handler_result {
  auto const number = std::get<0>(call.result());
  if (number > 3) {
    return std::unexpected(etcli::handler_failure{.name_ = "no_such_note", .message_ = "no note has that number"});
  }
  std::println("removed note {}", number);
  return {};
}
```

`name_` and `message_` are views and must outlive the run: string literals do.

## The handler table

The handlers sit in a table beside the tree, each named by the command's path
without the root, words separated by one space. `on<"">` is the root. A path
is a canonical name, never an alias.

```cpp
  auto const table     = etcli::handlers<tree>(etcli::on<"add">(add_note), etcli::on<"remove">(remove_note));
```

The table is checked against the tree when it is declared, and each check
stops the build: a path that names no command, a command named by two
entries, and a handler that cannot be called with its command's invocation or
does not return `handler_result`. A command with no entry has no handler, and
`run` writes its help instead. A handler is called through a const reference,
so a lambda that changes its own state must keep that state outside itself.
The table is copied from the handlers it is given.

## Running

```cpp
  etcli::stdio_writer       standard_out{stdout};
  etcli::stdio_writer       standard_error{stderr};
  etcli::environment_lookup lookup{environment};

  return etcli::run(tree, table, arguments,
                    etcli::run_options{.stdout_             = standard_out,
                                       .stderr_             = standard_error,
                                       .version_            = "notes 1.0.0",
                                       .environment_        = lookup,
                                       .stdout_is_terminal_ = ::isatty(::fileno(stdout)) != 0});
```

`stdout` and `stderr` are macros, which `import std;` cannot carry, so a
program that names them includes `<cstdio>` before its imports.
`etcli::stdio_writer` wraps a `std::FILE*`: it writes with `std::fwrite` and
flushes with `std::fflush`. A `writer` is a reference to any object whose call
operator takes a `std::string_view` and returns `bool` (false when the write
failed), and whose `flush()`, when it has one, the runner calls. Writers,
the environment lookup and the failure hook are references and bind to
lvalues that must outlive the run; a temporary or a plain function is
rejected at compile time.

`run` returns the exit code and never exits:

| What happened | Written | Code |
|---|---|---|
| `--help`, `-h`, or a command that matched and has no handler | the command's help to stdout | `success_`, 0 |
| A parse error, or a value that does not convert | one `error: ...` line to stderr | `parse_error_`, 2 |
| A handler failed | `error: <name>` or `error: <name>: <message>` to stderr | `handler_error_`, 1 |
| A handler succeeded | whatever the handler wrote | `success_`, 0 |
| A write or a flush failed | nothing more | `write_error_`, 1 |

`run_options::exit_codes_` changes the four codes. `on_handler_failure_` is a
hook that receives the failure and the stderr writer and returns an exit code,
or `std::nullopt` to use `handler_error_`; when it is set, the runner writes no
line of its own. A parse error line is written whole, however long the
offending token is, and a help page is never truncated: its buffer is sized at
compile time to the largest page of the tree.

A value that does not convert (`remove many` where a number is expected, or
`add x --remind 5x` where a duration is) is reported as
`error: invalid value for 'number'`, naming the option or positional, and exits
with the parse error code. A value that a validator rejects is a parse error
and so is written as `error: invalid value '5000': must be at most 999`
(`notes remove 5000`), with no handler and the same code; so is one that the
environment fallback inserted.

## Version and about

With `version_` set, a sole argument `--version`, or the word `version`, writes
the version and a newline to stdout and returns `success_`. `--about` and
`about` write `about_`, or `<root name> <version>` when `about_` is empty.
They apply only when they are the only argument, so `notes -v --version` is
parsed normally, and a root command named `version` (or `about`) wins over the
word. With neither text set, the tokens are parsed as any others.

## Completion requests

The completion scripts that [`etcli.generate`](generating-outputs.md) writes ask
the program for dynamic candidates with `<program> __complete <--option>
<prefix>`. `run` answers that request first, before `--version` and before
parsing, through `run_options::providers_`, a table declared beside the tree with
`etcli::providers<tree>(etcli::provide<"branches">(fn))`. Candidates go to stdout
one per line and the code is `success_` (`write_error_` when a write failed);
with no providers, or no option of that name, nothing is written. No handler runs
and the environment is not read. A program that parses by itself calls
`etcli::complete(tree, providers, words, writer)` with the tokens after
`__complete`. A first argument `__complete` is always taken as the completion
request; `__complete` after another argument is an ordinary word.

## Colour

Help is coloured when `color_` is `color_mode::always`, never when it is
`never`, and for `automatic`, the default, when `stdout_is_terminal_` is true
and the lookup finds no `NO_COLOR`. Any value of `NO_COLOR`, the empty one
included, turns colour off, and without a lookup it is never seen. Section
headers are bold and command and option names cyan; the layout is the plain
page's, and with the escape sequences removed the page is the same bytes.
Errors and warnings are never coloured. A program that renders help itself
gets the same from the core:

```cpp
etcli::render_help(tree, command, sink, etcli::render_options{.color_ = true});
```

(From [tests/render.t.cpp](../../tests/render.t.cpp), which asserts the
coloured pages whole.)

## Deprecation warnings

After a successful parse and before the handler, the runner writes a warning
line to stderr: `warning: 'delete' is deprecated; use remove` for the selected
command when it is deprecated, then one line for each deprecated option the
command line used, however it was spelled and however often. The line is
`warning: '<name>' is deprecated`, then `; use <replacement>` and `; <message>`
when the declaration has them. The option's name is its canonical long name.
Ancestors' options come first, and each command's in declaration order. A
deprecated ancestor of the selected command does not warn. An option filled
from the environment warns as if it had been typed. From
[tests/run_policy.t.cpp](../../tests/run_policy.t.cpp):

```text
warning: 'legacy' is deprecated; use copy; gone soon
warning: '--old' is deprecated; use --new; removed in 2.0
warning: '--older' is deprecated
warning: '--stale' is deprecated; use --fresh
```

## The environment fallback

An option that declares `environment_` is filled from that variable when the
command line leaves it out. `run` asks the lookup in `run_options` for each such
option, and inserts `--name value` after the last command word of the line
before the parse, so every check applies to the value as to a typed one: a
required option is satisfied by it, a `choice` is checked, a number is
converted. The command line wins under every spelling: the long name, an alias,
the short name, `--name=value`, `--no-name` and a cluster all name the option.
A value that another option reads as its own (`--tag --profile`) does not.

- A `set_true` option takes `true` or `false` only; anything else fails like
  `--color=yes` typed. An `append` option receives the whole value as one item.
- An option in a mutual-exclusion or exactly-one group is not read when a
  partner is named on the command line; an at-least-one partner does not stop it.
- A root with subcommands and no command word (`tool` alone, or `tool group`
  where `group` has children) is a help request, and inserts nothing.
- A hidden option is filled like any other.

`parse` and `dispatch` take no lookup and never read the environment: a
required option the variable would have satisfied is still missing there.
A program that wants the augmented line for its own parse calls
`etcli::with_environment` with storage of its own. From
[tests/environment.t.cpp](../../tests/environment.t.cpp):

```cpp
  etcli::environment_storage<tree, etcli::environment_argument_capacity<tree>> storage{};
  etcli::environment_lookup const                                              lookup{env};
  tokens_of<2> const                                                           tokens{"copy", "a.txt"};
  auto const augmented = etcli::with_environment(tree, etcli::borrowed_arguments::from_arguments(tokens), lookup, storage);
```

It returns `std::expected<borrowed_arguments, parse_error>`. When the storage
cannot hold the arguments and the insertions the result is `capacity_exceeded`,
never a silent skip; `environment_argument_capacity<Tree>` is what `run` uses
and always fits what the parse itself accepts. A `set_true` option takes `true`
or `false`: `with_environment` inserts `--name=true` or `--name=false` as one
token, in a buffer of the storage sized from the tree's longest such name. Any
other value is an `unexpected_option_value` error returned for that option, with
the whole value from the lookup as its token (`from_environment()` is true) and
the line `error: option takes no value '--color=definitely-not-a-bool'`, however
long the value is; nothing is shortened. The views the lookup returns must
outlive the parse and the handler.

## dispatch

`etcli::dispatch(tree, table, arguments, writer)` is the runner's core with the
policy taken out: it parses, calls the matched handler, or writes plain help or
the parse error to its one writer. It never colours, warns, reads the
environment or chooses an exit code. It returns a `dispatch_result`:
`outcome_` says which of help, no handler, handled, parse error or invalid
value happened, and `error_`, `failure_` and `action_error_` carry the failure.
Use it when a program wants the runner's handler checking and nothing else.

## Testing a run

Writers are objects you own, so a test passes ones that keep what they are
given. From [tests/run.t.cpp](../../tests/run.t.cpp), a writer over an array:

```cpp
template <std::size_t Capacity>
struct memory_writer {
  std::array<char, Capacity> buffer_{};
  std::size_t                size_{};
  std::size_t                flushes_{};
  std::size_t                writes_{};

  constexpr auto operator()(std::string_view text) -> bool {
    ++writes_;
    if (text.size() > Capacity - size_) {
      return false;
    }
    for (char const character : text) {
      buffer_.at(size_++) = character;
    }
    return true;
  }

  constexpr auto flush() -> bool {
    ++flushes_;
    return true;
  }

  [[nodiscard]] constexpr auto view() const -> std::string_view {
    return {buffer_.data(), size_};
  }
};
```

It is `constexpr`, so with `constexpr` handlers a whole run, its exit code and
every byte it wrote, is checked in a `static_assert`:

```cpp
static_assert(constant_streams(bogus, {}, false, "", "error: unrecognized option '--bogus'\n", 2));
static_assert(constant_streams(failing, {}, true, "", "error: boom: loudly\n", 1));
static_assert(constant_streams(deprecated, {}, false, "", "warning: '--old' is deprecated\n", 0));
static_assert(constant_streams(version_word, "tool 9", false, "tool 9\n", "", 0));
```

## What a failed write does

A writer that returns `false`, or a flush that fails, stops the run: nothing
more is written to either stream, no handler that had not yet run is called, and
`run` returns `exit_codes::write_error_` (default 1) whatever it would have
returned otherwise. That includes a handler that succeeded and a stdout that
then fails to flush. `dispatch_result::write_failed()` says the same for
`dispatch`, which writes to one writer and leaves the exit code to its caller.
After a failed write `outcome_` is the step the run had reached; a failed
warning write before any handler reports `no_handler`.

A value that does not convert is a `dispatch_outcome::invalid_value`: the line
`error: invalid value for '--count'` (`'number'` for a positional), the parse
error code and no handler.
