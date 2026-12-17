// pack: a program that writes its own completion scripts, man pages and schema.
//
// Shows `etcli.generate`. The outputs are constants made while the program is
// compiled, so they cost nothing at run time and nothing is allocated to make
// them. The library writes no file: a hidden `generate` command hands each
// artifact to the program's own code, here one that writes a directory a
// packager can install from. A dynamic completion (`--branch`) is answered by the
// program itself: the generated scripts call `pack __complete --branch <prefix>`
// and `run` routes that to the provider.
//
//   pack generate --to out
//   pack __complete --branch ma
//   pack checkout --branch main
//
// `stdout` and `stderr` are macros, so `import std;` cannot carry them; a
// program that wants them includes <cstdio> before the imports.
#include <cstdio>

import std;
import etcli;
import etcli.run;
import etcli.generate;

namespace {

// --- the command tree ---------------------------------------------------------
constexpr auto tree = etcli::cmd({
    .name_    = "pack",
    .summary_ = "Check out branches",
    .options_ = etcli::options(etcli::opt({.long_name_   = "--color",
                                           .description_ = "When to colour output",
                                           .value_       = etcli::value_kind::choice,
                                           .action_      = etcli::option_action::set,
                                           .completion_  = etcli::choice_completion("auto", "always", "never")})),
    .subcommands_ =
        etcli::subcommands(etcli::cmd({
                               .name_    = "checkout",
                               .summary_ = "Switch branch",
                               .options_ = etcli::options(etcli::opt({.long_name_   = "--branch",
                                                                      .short_name_  = 'b',
                                                                      .description_ = "The branch to switch to",
                                                                      .value_       = etcli::value_kind::text,
                                                                      .action_      = etcli::option_action::set,
                                                                      .completion_  = etcli::dynamic_completion("branches")})),
                           }),
                           // Hidden: left out of help, completion, the man pages and the schema.
                           etcli::cmd({
                               .name_       = "generate",
                               .summary_    = "Write the generated files",
                               .visibility_ = etcli::visibility::hidden,
                               .options_    = etcli::options(etcli::opt({.long_name_   = "--to",
                                                                         .description_ = "The directory to write into",
                                                                         .value_       = etcli::value_kind::path,
                                                                         .action_      = etcli::option_action::set,
                                                                         .value_name_  = "DIR",
                                                                         .completion_  = etcli::directory_completion()})),
                           })),
});

static_assert(etcli::valid(tree));

// --- the documentation --------------------------------------------------------
// [docs]
// What the man page and the schema add to the tree. The table is checked against
// the tree here: a path that names no command is a compile error.
inline constexpr auto docs = etcli::docs<tree>(
    etcli::document<"">({.license_ = "MIT", .version_ = "1.0.0"}),
    etcli::document<"checkout">(
        {.examples_   = etcli::examples(etcli::example({.title_ = "Switch", .command_ = "pack checkout --branch main"})),
         .exit_codes_ = etcli::exit_statuses(etcli::exit_status({.code_ = 0, .description_ = "Switched."}),
                                             etcli::exit_status({.code_ = 1, .description_ = "No such branch."}))}));
// [docs]

// --- the outputs, as constants ------------------------------------------------
// [artifacts]
// Each is a `generated<N>` made at compile time, and the artifact points into it.
// `man_page_artifacts` is one per page: the root and every visible command.
constexpr auto man_pages = etcli::man_page_artifacts<tree, docs>();
constexpr auto bash      = etcli::completion_artifact<etcli::shell::bash, tree>();
constexpr auto zsh       = etcli::completion_artifact<etcli::shell::zsh, tree>();
constexpr auto fish      = etcli::completion_artifact<etcli::shell::fish, tree>();
constexpr auto schema    = etcli::schema_artifact<tree, docs>();
// [artifacts]

// --- the handlers -------------------------------------------------------------
constexpr std::size_t checkout_command = 1;
constexpr std::size_t generate_command = 2;

auto checkout(etcli::invocation<tree, checkout_command> const& call) -> etcli::handler_result {
  auto const branch = std::get<0>(call.result());
  std::println("on branch {}", branch.empty() ? std::string_view{"main"} : branch);
  return {};
}

// [write]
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
// [write]

// --- the dynamic completion ---------------------------------------------------
// [provider]
// A provider offers candidates for the name the tree reserved. It need not
// filter by the prefix: the generated scripts do. A candidate with a space, a
// quote or a `$` is skipped, because the script's shell would expand it.
constexpr auto branches = [](std::string_view, etcli::candidate_writer& out) {
  for (std::string_view const name : {"main", "master", "feature/completion", "release/1.0"}) {
    out.add(name);
  }
};
// [provider]

} // namespace

auto main(int argc, char const* const* argv) -> int {
  // [run]
  auto const table     = etcli::handlers<tree>(etcli::on<"checkout">(checkout), etcli::on<"generate">(generate));
  auto const providers = etcli::providers<tree>(etcli::provide<"branches">(branches));
  auto const arguments = etcli::borrowed_arguments::from_process(argc, argv);

  etcli::stdio_writer standard_out{stdout};
  etcli::stdio_writer standard_error{stderr};

  // `run` answers `pack __complete <--option> <prefix>` through `providers_`.
  return etcli::run(tree, table, arguments,
                    etcli::run_options{.stdout_ = standard_out, .stderr_ = standard_error, .providers_ = providers});
  // [run]
}
