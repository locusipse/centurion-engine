// notes: a program run by `etcli::run`.
//
// Shows what `etcli.run` adds to the parser: handlers attached to commands by
// path, the exit-code policy, `--version`, deprecation warnings for an option and
// a command, a hidden command, an option filled from the environment, a "did you
// mean" for a mistyped command, help coloured for a terminal, a failure a
// handler reports, and values: a `duration` option (`--remind`), a `path` option
// whose help names its value (`--attach <FILE>`) and a validator that bounds a
// note's number. `main` is the whole of the
// process-facing code: it names the streams, says whether stdout is a terminal
// and how to read the environment, and returns the code `run` gives it.
//
//   notes add "buy milk" --tag home
//   notes add "call Ada" --remind 90m --attach ada.txt
//   notes remove 5000
//   NOTES_TAG=work notes add "send report"
//   notes remove 7
//   notes delete 7
//   notes lst
//   notes --version
//
// `stdout` and `stderr` are macros, so `import std;` cannot carry them; a
// program that wants them includes <cstdio> and <unistd.h> before the imports.
#include <cstdio>
#include <unistd.h>

import std;
import etcli;
import etcli.run;

namespace {

// --- the command tree ---------------------------------------------------------
// [validator]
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
// [validator]

// [declare]
constexpr auto tree = etcli::cmd({
    .name_    = "notes",
    .summary_ = "Keep short notes",
    .options_ = etcli::options(
        etcli::opt({.long_name_   = "--verbose",
                    .short_name_  = 'v',
                    .description_ = "Say more",
                    .value_       = etcli::value_kind::boolean,
                    .action_      = etcli::option_action::count}),
        etcli::opt({.long_name_   = "--legacy",
                    .description_ = "The old format",
                    .visibility_  = etcli::visibility::deprecated,
                    .deprecation_ = etcli::deprecation{.replacement_ = "--verbose", .message_ = "removed in 2.0"}})),
    .subcommands_ = etcli::subcommands(
        etcli::cmd({
            .name_    = "add",
            .summary_ = "Add a note",
            .options_ = etcli::options(
                etcli::opt({.long_name_   = "--tag",
                            .short_name_  = 't',
                            .description_ = "Label the note; repeatable",
                            .value_       = etcli::value_kind::text,
                            .action_      = etcli::option_action::append,
                            .environment_ = "NOTES_TAG"}),
                // A duration is `500ms`, `10m`, `1h` or seconds, and arrives as
                // `std::chrono::nanoseconds`. A path is text that completes file
                // names and that help shows as `<path>`; `.value_name_ = "FILE"`
                // is what makes help call it `<FILE>` instead.
                etcli::opt({.long_name_ = "--remind", .description_ = "Remind me after", .value_ = etcli::value_kind::duration}),
                etcli::opt({.long_name_   = "--attach",
                            .description_ = "Attach a file",
                            .value_       = etcli::value_kind::path,
                            .value_name_  = "FILE"})),
            .positionals_ = etcli::positionals(etcli::pos({.name_ = "text", .description_ = "What to remember"})),
        }),
        etcli::cmd({
            .name_        = "remove",
            .summary_     = "Remove a note",
            .positionals_ = etcli::positionals(etcli::pos({.name_        = "number",
                                                           .description_ = "The note's number",
                                                           .value_       = etcli::value_kind::unsigned_integer,
                                                           .validator_   = note_number})),
        }),
        etcli::cmd({.name_ = "list", .summary_ = "List the notes"}),
        // Still selectable, but a warning names what replaces it; a hidden command
        // is left out of help and never suggested.
        etcli::cmd({.name_        = "delete",
                    .summary_     = "Remove a note",
                    .visibility_  = etcli::visibility::deprecated,
                    .deprecation_ = etcli::deprecation{.replacement_ = "remove"},
                    .positionals_ = etcli::positionals(etcli::pos({.name_        = "number",
                                                                   .description_ = "The note's number",
                                                                   .value_       = etcli::value_kind::unsigned_integer,
                                                                   .validator_   = note_number}))}),
        etcli::cmd({.name_ = "debug", .summary_ = "Show internals", .visibility_ = etcli::visibility::hidden})),
});

static_assert(etcli::valid(tree));
// [declare]

// Pre-order command numbers: the root is 0, then `add`, `remove` and `list`.
constexpr std::size_t root_command   = 0;
constexpr std::size_t add_command    = 1;
constexpr std::size_t remove_command = 2;

// --- the handlers -------------------------------------------------------------
// [handlers]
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

// `list` has no handler: `run` writes its help instead.
// [handlers]

// The environment lookup: `run` asks it for `NO_COLOR`, and for the variable of
// each option that names one and that the command line left out (`NOTES_TAG`
// here). A name arrives as a
// view, and `getenv` wants a terminated string, so it is copied into a small
// buffer rather than into a `std::string`. It is a lambda because a lookup is a
// reference to an object, not to a function.
constexpr auto environment = [](std::string_view name) -> std::optional<std::string_view> {
  std::array<char, 64> key{};
  if (name.size() >= key.size()) {
    return std::nullopt;
  }
  std::ranges::copy(name, key.begin());
  char const* const value = std::getenv(key.data());
  return value == nullptr ? std::nullopt : std::optional<std::string_view>{value};
};

} // namespace

auto main(int argc, char const* const* argv) -> int {
  // [run]
  auto const table     = etcli::handlers<tree>(etcli::on<"add">(add_note), etcli::on<"remove">(remove_note));
  auto const arguments = etcli::borrowed_arguments::from_process(argc, argv);

  etcli::stdio_writer       standard_out{stdout};
  etcli::stdio_writer       standard_error{stderr};
  etcli::environment_lookup lookup{environment};

  return etcli::run(tree, table, arguments,
                    etcli::run_options{.stdout_             = standard_out,
                                       .stderr_             = standard_error,
                                       .version_            = "notes 1.0.0",
                                       .environment_        = lookup,
                                       .stdout_is_terminal_ = ::isatty(::fileno(stdout)) != 0});
  // [run]
}
