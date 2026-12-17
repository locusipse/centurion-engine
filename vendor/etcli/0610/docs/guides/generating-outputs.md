# Generating outputs

`import etcli.generate;` is a third module. From the tree it writes what a
program ships beside its binary: completion scripts for bash, zsh and fish, man
pages, a JSON schema of the commands, and the files a packager installs. A
program that never does this links `etcli::etcli` (and perhaps `etcli::run`) and
compiles none of it.

```cmake
target_link_libraries(etcli_consumer PRIVATE etcli::etcli etcli::run etcli::generate)
```

(That line is from [tests/consumer/CMakeLists.txt](../../tests/consumer/CMakeLists.txt).)

`etcli::generate` links `etcli::etcli` and nothing else, and neither of the other
modules imports it. Like the rest of the library it never allocates, and it
writes no file: creating a directory, writing, compressing and installing are
the program's or its packager's. The complete program below is
[examples/pack.cpp](../../examples/pack.cpp).

## Into a sink, or as a constant

Every generator comes in two forms. The first writes into a `text_sink` over
storage you own and returns what `render_help` does: how much was written, how
much the whole output needs, and whether the sink was too small.

```cpp
std::array<char, 8192> storage{};
etcli::text_sink       sink{storage};
auto const             result = etcli::completion_script<etcli::shell::fish>(tree, sink);
CHECK_FALSE(result.truncated_);
CHECK(result.size_ == fish_script.size());
CHECK(sink.view() == fish_script.view());
```

A sink too small keeps what fits and counts the rest, so an empty span measures
the output with the same code, and nothing is ever presented as whole that is
not.

```cpp
std::array<char, 16> tiny{};
etcli::text_sink     sink{tiny};
auto const           result = etcli::completion_script<etcli::shell::fish>(tree, sink);
CHECK(result.truncated_);
CHECK(result.size_ == tiny.size());
CHECK(result.required_ == fish_script.size());
CHECK(sink.view() == fish_script.view().substr(0, tiny.size()));

// An empty span measures: the same code path says how much room to make.
etcli::text_sink measure{std::span<char>{}};
CHECK(etcli::man_page(tree, 1, docs, measure).required_ == copy_page.size());
```

The second form is a constant. It is made while the program is compiled, sized
exactly (`etcli::generated<N>` holds N characters, without a terminator), and
costs nothing at run time. `etcli::completion_script<etcli::shell::fish, tree>()`
is the whole fish script, and a `static_assert` can compare it with text, as
`tests/generate.t.cpp` does for every output. A constant takes the tree as a
template argument, and the documentation table and the options, which are
objects, as `inline constexpr` objects with static storage.

| Output | Into a sink | As a constant |
|---|---|---|
| Completion script | `completion_script<shell>(tree, sink, options)` | `completion_script<shell, tree, options>()` |
| One man page | `man_page(tree, command, docs, sink, options)` | `man_page<tree, "copy", docs, options>()` |
| Every man page | `man_pages(tree, docs, sink, options)` | `man_page_artifacts<tree, docs, options>()` |
| Man page name | `man_page_name(tree, command, sink)` | `man_page_name<tree, "copy">()` |
| Schema | `schema_json(tree, docs, sink, options)` | `schema_json<tree, docs, options>()` |

`""` is the root in a path. `completion_options`, `man_options` and
`schema_options` all have `include_hidden_` (default `false`) and
`include_deprecated_` (default `true`): a hidden or left-out command takes its
whole subtree with it, and a constraint group appears only when every member does.

## Completion scripts

`completion_script` offers commands, options with their short forms, `--help` and
`-h`, `choice` and static candidates, files and directories, values after an
option, `--name=<prefix>` and, in bash and zsh, `-x<prefix>`. Aliases of commands
are not offered. A script is etcli-zig's, byte for byte, for a tree both can
declare.

A script embeds each static candidate inside a word list that the user's shell
expands. A candidate with a space, a quote, a `$` or any character but letters,
digits and `- _ . / @ % + , =` would change what the script means, so `valid`
rejects such a `choice` or static candidate when the tree is declared, as
etcli-zig does, and no generator meets one. A provider's candidates are known
only at run time, and `complete` skips one with any other character and writes
the rest. A `dynamic` completion calls the program:
`<program> __complete <--option> <prefix>`.

## Dynamic completion

The tree reserves a provider's name (`dynamic_completion("branches")`); the program
gives it a function, in a table beside the tree that is checked against it, as
handlers are. A name no completion declares, a name given twice and a function
that does not take a prefix and a `candidate_writer` are compile errors.

```cpp
// A provider offers candidates for the name the tree reserved. It need not
// filter by the prefix: the generated scripts do. A candidate with a space, a
// quote or a `$` is skipped, because the script's shell would expand it.
constexpr auto branches = [](std::string_view, etcli::candidate_writer& out) {
  for (std::string_view const name : {"main", "master", "feature/completion", "release/1.0"}) {
    out.add(name);
  }
};
```

`run` answers `__complete` first, before parsing anything, writing the candidates
to stdout one per line and returning `success_`. The same request is `etcli::complete`
for a program that does not use `run`.

```cpp
auto const table     = etcli::handlers<tree>(etcli::on<"checkout">(checkout), etcli::on<"generate">(generate));
auto const providers = etcli::providers<tree>(etcli::provide<"branches">(branches));
auto const arguments = etcli::borrowed_arguments::from_process(argc, argv);

etcli::stdio_writer standard_out{stdout};
etcli::stdio_writer standard_error{stderr};

// `run` answers `pack __complete <--option> <prefix>` through `providers_`.
return etcli::run(tree, table, arguments,
                  etcli::run_options{.stdout_ = standard_out, .stderr_ = standard_error, .providers_ = providers});
```

`candidate_writer::add` writes a candidate and a newline only when it is not empty
and uses the characters above, the same ones a script's static list allows: the
shell reads this output and expands it, so a provider that returns `$(rm -rf ~)`
writes nothing for it (`skipped()` counts it). With no option of that name, no
providers or no provider of the name, nothing is written and nothing flushed.

## Documentation

A man page and the schema carry what the tree does not: examples, exit statuses,
see also, notes, files, bugs, authors, the home page, the licence, the copyright,
the version and the source address. It lives in a table beside the tree, keyed
by command path and with bounds of its own (`doc_capacities`), not in the tree
where every command of every tree would carry arrays sized for paragraphs.

```cpp
// What the man page and the schema add to the tree. The table is checked against
// the tree here: a path that names no command is a compile error.
inline constexpr auto docs = etcli::docs<tree>(
    etcli::document<"">({.license_ = "MIT", .version_ = "1.0.0"}),
    etcli::document<"checkout">(
        {.examples_   = etcli::examples(etcli::example({.title_ = "Switch", .command_ = "pack checkout --branch main"})),
         .exit_codes_ = etcli::exit_statuses(etcli::exit_status({.code_ = 0, .description_ = "Switched."}),
                                             etcli::exit_status({.code_ = 1, .description_ = "No such branch."}))}));
```

`document<"copy">({...})` names the command by its canonical path (`""` is the
root). The table is checked as it is declared: a path that names no command, a
path given twice, an example with no command or two with one title, an exit
status with no description or documented twice, an empty list entry and a text
over the bound are compile errors. `etcli::no_docs` is the table of a program that
documents nothing.

## Man pages

`man_page` writes one page; `man_pages` writes the root's and every visible
descendant's, depth first, one after another; `man_page_count` and
`man_page_command` walk the same pages so a program can write them to separate
files. `man_page_name` gives `tool-remote-add` for `tool remote add`. The layout
is etcli-zig's: NAME, SYNOPSIS, DESCRIPTION, COMMANDS, OPTIONS, FLAG GROUPS (the
name it gives constraint groups), ENVIRONMENT, ARGUMENTS and then the sections
the table supplies. The date defaults to `1970-01-01`, so the output is
reproducible. `man_options{.section_ = ...}` takes 1 to 9; anything else writes
nothing, and a constant is a compile error.

```cpp
constexpr auto copy_page = etcli::man_page<tree, "copy", docs>();
static_assert(copy_page.view() == ".TH \"TOOL-COPY\" \"1\" \"1970-01-01\" \"\" \"\"\n"
                                  ".SH NAME\n"
                                  "tool-copy \\- Copy files\n"
                                  ".SH SYNOPSIS\n"
                                  ".B tool copy\n"
                                  ".RI \" [OPTIONS] <source> [dest]\"\n"
                                  ".SH DESCRIPTION\n"
                                  "Copy files\n"
                                  ".SH OPTIONS\n"
                                  ".TP\n"
                                  ".B \\-\\-verbose, \\-v\n"
                                  "type: bool\n"
                                  "Be loud\n"
                                  ".TP\n"
                                  ".B \\-\\-mode fast|slow\n"
                                  "type: choice, value: fast|slow\n"
                                  "Run mode\n"
                                  ".TP\n"
                                  ".B \\-\\-old\n"
                                  "type: bool\n"
                                  "Legacy\n"
                                  "Deprecated; use --mode; soon gone.\n"
                                  ".TP\n"
                                  ".B \\-\\-force, \\-f\n"
                                  "type: bool\n"
                                  "Overwrite\n"
                                  ".SH ARGUMENTS\n"
                                  ".TP\n"
                                  ".I source\n"
                                  "type: path\n"
                                  "Input path\n"
                                  ".TP\n"
                                  ".I dest\n"
                                  "type: path, optional\n"
                                  "Output path\n"
                                  ".SH EXAMPLES\n"
                                  ".SS Basic\n"
                                  ".TP\n"
                                  ".B tool copy a b\n"
                                  "Copies a to b.\n"
                                  ".SH EXIT STATUS\n"
                                  ".TP\n"
                                  ".B 0\n"
                                  "Success.\n");
```

## The schema

`schema_json` writes the commands as compact JSON on one line, `schemaVersion` 1,
in etcli-zig's layout: a flat `commands` list and, with
`include_command_tree_`, a nested `commandTree`. `include_docs_` and
`include_environment_` leave out the descriptions with `docs`, and `env` with
`envBehavior`. Every C0 control character in a text is escaped. One thing differs
on purpose from etcli-zig: `completion` reports what the tree declares, so a
`choice` option lists its candidates and a `path` argument says `files`
([parity.md](../parity.md#differences-in-what-is-generated)).

## Packaging artifacts

An `artifact` is a file name, the data and a hint where it is usually installed.
Only the constants make artifacts, because an artifact holds views and a library
that never allocates has no storage to give them but its own static storage.

```cpp
// Each is a `generated<N>` made at compile time, and the artifact points into it.
// `man_page_artifacts` is one per page: the root and every visible command.
constexpr auto man_pages = etcli::man_page_artifacts<tree, docs>();
constexpr auto bash      = etcli::completion_artifact<etcli::shell::bash, tree>();
constexpr auto zsh       = etcli::completion_artifact<etcli::shell::zsh, tree>();
constexpr auto fish      = etcli::completion_artifact<etcli::shell::fish, tree>();
constexpr auto schema    = etcli::schema_artifact<tree, docs>();
```

| Artifact | Name | Hint |
|---|---|---|
| Man page | `<page name>.1`, such as `tool-remote-add.1` | `share/man/man1` |
| bash | `<root>.bash` | `share/bash-completion/completions` |
| zsh | `_<root>` | `share/zsh/site-functions` |
| fish | `<root>.fish` | `share/fish/vendor_completions.d` |
| Schema | `<root>.schema.json` | `share/doc/schemas` |

The program writes them. The example hides a `generate` command for the purpose
and puts each file under a directory it is given:

```cpp
// The program does what the library does not: make the directory and write each
// artifact to the place its hint suggests, under the directory it was given.
auto write_artifact(std::filesystem::path const& root, etcli::artifact const& artifact) -> bool {
  auto const directory = root / artifact.destination_hint_;
  std::filesystem::create_directories(directory);
  std::ofstream file{directory / artifact.name_, std::ios::binary};
  file << artifact.data_;
  std::println("wrote {}/{}", artifact.destination_hint_, artifact.name_);
  return file.good();
}

auto generate(etcli::invocation<tree, generate_command> const& call) -> etcli::handler_result {
  std::filesystem::path const root{std::get<0>(call.result()).empty() ? std::string_view{"out"} : std::get<0>(call.result())};
  auto                        ok = true;
  for (auto const& page : man_pages) {
    ok = write_artifact(root, page) && ok;
  }
  for (auto const& artifact : {bash, zsh, fish, schema}) {
    ok = write_artifact(root, artifact) && ok;
  }
  if (!ok) {
    return std::unexpected(etcli::handler_failure{.name_ = "write_failed"});
  }
  return {};
}
```

## Where it differs from etcli-zig

For a tree both libraries can declare, the tests compare the generators' output
with etcli-zig's own, file by file. The differences, each because the two
declarations cannot say the same thing, are listed in
[parity.md](../parity.md#differences-in-what-is-generated).
