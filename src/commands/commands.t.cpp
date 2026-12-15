// The command families as a consumer binary uses them (ADR-0025, ADR-0037): its own global defaults, only the
// families it chooses, its own commands beside them, and the exit codes and failure text the failure hook gives.
#include <catch2/catch_test_macros.hpp>

import centurion.engine.commands;
import centurion.engine.runtime;
import etcli;
import etcli.run;
import std;

namespace {

namespace commands = centurion::engine::commands;
using commands::declare;

// A temporary directory removed when the test ends.
struct scratch {
  std::filesystem::path path_ = std::filesystem::temp_directory_path() /
                                std::format("engine-commands-{}", std::chrono::steady_clock::now().time_since_epoch().count());
  scratch() {
    std::filesystem::create_directories(path_);
  }
  scratch(scratch const&)                    = delete;
  auto operator=(scratch const&) -> scratch& = delete;
  ~scratch() {
    auto ignored = std::error_code{};
    std::filesystem::remove_all(path_, ignored);
  }
};

struct outcome {
  int         code_{};
  std::string out_;
  std::string err_;
};

// Runs @p words against the tree and the entries a consumer binary would build.
template <auto Tree, typename... Parts> auto run_words(std::vector<std::string> words, Parts&&... parts) -> outcome {
  auto       out   = std::ostringstream{};
  auto       err   = std::ostringstream{};
  auto       host  = commands::session{centurion::engine::runtime::runtime_options{}, out, err};
  auto const table = commands::handlers_of<Tree>(std::forward<Parts>(parts)(host)...);
  words.insert(words.begin(), "consumer");
  auto pointers = std::vector<char const*>{};
  for (auto const& word : words) {
    pointers.push_back(word.c_str());
  }
  auto const code =
      etcli::run(Tree, table, etcli::borrowed_arguments::from_process(static_cast<int>(pointers.size()), pointers.data()),
                 host.run_options());
  return {.code_ = code, .out_ = out.str(), .err_ = err.str()};
}

constexpr commands::tree_defaults variable_defaults{.database_variable_ = "ENGINE_COMMANDS_TEST_DATABASE",
                                                    .database_file_     = "unused.db"};

constexpr auto db_only = declare::cmd({.name_        = "consumer",
                                       .summary_     = "a consumer binary",
                                       .options_     = commands::global_options<variable_defaults>(),
                                       .subcommands_ = declare::subcommands(commands::db_family())});

} // namespace

TEST_CASE("a consumer's database variable names the database its commands open", "[commands]") {
  auto const space    = scratch{};
  auto const database = space.path_ / "consumer.db";
  REQUIRE(::setenv("ENGINE_COMMANDS_TEST_DATABASE", database.c_str(), 1) == 0);
  auto const migrated = run_words<db_only>({"db", "migrate"}, [](auto& host) { return commands::db_entries(host); });
  ::unsetenv("ENGINE_COMMANDS_TEST_DATABASE");
  INFO(migrated.out_ << migrated.err_);
  CHECK(migrated.code_ == 0);
  CHECK(std::filesystem::exists(database));
}

TEST_CASE("a consumer gets only the families its tree declares", "[commands]") {
  auto const space    = scratch{};
  auto const database = (space.path_ / "only-db.db").string();
  auto const entries  = [](auto& host) { return commands::db_entries(host); };
  CHECK(run_words<db_only>({"--database", database, "db", "status"}, entries).code_ == 0);
  auto const missing = run_words<db_only>({"--database", database, "run", "list"}, entries);
  CHECK(missing.code_ == static_cast<int>(commands::exit_code::usage));
  CHECK(missing.err_.find("run") != std::string::npos);
}

TEST_CASE("a consumer's own command sits beside the families, with the global options", "[commands]") {
  constexpr auto tree =
      declare::cmd({.name_        = "consumer",
                    .summary_     = "a consumer binary",
                    .options_     = commands::global_options<variable_defaults>(),
                    .subcommands_ = declare::subcommands(commands::db_family(),
                                                         declare::cmd({.name_ = "hello", .summary_ = "its own command"}))});
  auto const space = scratch{};
  auto const own   = [](auto& host) {
    return etcli::on<"hello">([&host](auto const& call) -> etcli::handler_result {
      auto invocation = host.open(commands::globals_of(call));
      invocation.out_ << "hello " << invocation.principal_ << '\n';
      return {};
    });
  };
  auto const said = run_words<tree>(
      {"--database", (space.path_ / "own.db").string(), "--principal", "ada", "hello"},
      [](auto& host) { return commands::db_entries(host); }, own);
  CHECK(said.code_ == 0);
  CHECK(said.out_ == "hello ada\n");
}

TEST_CASE("a consumer's own command can't take a family's path", "[commands]") {
  constexpr auto clash = declare::cmd({.name_        = "consumer",
                                       .summary_     = "a consumer binary",
                                       .subcommands_ = declare::subcommands(commands::run_family(), commands::run_family())});
  STATIC_CHECK_FALSE(etcli::valid(clash));
}

TEST_CASE("the exit codes keep their names, and a failure writes the text its handler left", "[commands]") {
  using commands::exit_code;
  for (auto const code : {exit_code::ok, exit_code::failure, exit_code::usage, exit_code::run_failed, exit_code::run_waiting,
                          exit_code::diverged}) {
    CHECK(commands::exit_code_named(commands::exit_code_name(code)) == code);
  }
  CHECK_FALSE(commands::exit_code_named("somebody_elses").has_value());

  auto written = std::string{};
  auto sink    = [&written](std::string_view text) {
    written += text;
    return true;
  };
  auto const reporter = commands::failure_reporter{};
  auto const code =
      reporter(etcli::handler_failure{.name_ = "run_waiting", .message_ = "blocked: it waits for a signal"}, etcli::writer{sink});
  CHECK(code == std::optional<int>{4});
  CHECK(written == "blocked: it waits for a signal\n");

  written.clear();
  CHECK(reporter(etcli::handler_failure{.name_ = "diverged"}, etcli::writer{sink}) == std::optional<int>{5});
  CHECK(written.empty());

  CHECK_FALSE(reporter(etcli::handler_failure{.name_ = "no_such_file", .message_ = "x.lua"}, etcli::writer{sink}).has_value());
  CHECK(written == "error: no_such_file: x.lua\n");
}

TEST_CASE("an exception a command lets out is an error on stderr and exit code 1", "[commands]") {
  constexpr auto tree =
      declare::cmd({.name_        = "consumer",
                    .summary_     = "a consumer binary",
                    .options_     = commands::global_options<variable_defaults>(),
                    .subcommands_ = declare::subcommands(declare::cmd({.name_ = "boom", .summary_ = "throws"}))});
  auto const space   = scratch{};
  auto const thrower = [](auto& host) {
    return etcli::on<"boom">(
        commands::handle(host, +[](commands::context&) -> commands::exit_code { throw std::runtime_error{"boom"}; }));
  };
  auto const thrown = run_words<tree>({"--database", (space.path_ / "boom.db").string(), "boom"}, thrower);
  CHECK(thrown.code_ == static_cast<int>(commands::exit_code::failure));
  CHECK(thrown.err_ == "error: boom\n");
  CHECK(thrown.out_.empty());
}

namespace {

// A consumer whose tree outgrows the default profile (40 nodes, 8 options of 80 characters): every family, and two
// groups of its own with six commands, in a profile it chose.
constexpr etcli::capacities roomy{.max_text_          = 96,
                                  .max_aliases_       = 1,
                                  .max_candidates_    = 4,
                                  .max_options_       = 10,
                                  .max_positionals_   = 3,
                                  .max_group_members_ = 2,
                                  .max_constraints_   = 1,
                                  .max_children_      = 24,
                                  .max_nodes_         = 64};

constexpr auto roomy_tree = [] {
  using roomy_declare = commands::declare_for<roomy>;
  return roomy_declare::cmd(
      {.name_        = "consumer",
       .summary_     = "a consumer binary with many commands of its own",
       .options_     = commands::global_options<variable_defaults, roomy>(),
       .subcommands_ = roomy_declare::subcommands(
           commands::db_family<roomy>(), commands::bundle_family<roomy>(), commands::script_family<roomy>(),
           commands::definition_family<roomy>(), commands::run_family<roomy>(), commands::interaction_family<roomy>(),
           commands::serve_family<roomy>(),
           roomy_declare::cmd({.name_        = "terminal",
                               .summary_     = "terminal sessions",
                               .subcommands_ = roomy_declare::subcommands(
                                   roomy_declare::cmd({.name_ = "attach", .summary_ = "attach to a session"}),
                                   roomy_declare::cmd({.name_ = "list", .summary_ = "list sessions"}))}),
           roomy_declare::cmd(
               {.name_        = "colours",
                .summary_     = "colour checks",
                .subcommands_ = roomy_declare::subcommands(
                    roomy_declare::cmd({.name_ = "inspect", .summary_ = "inspect a palette"}),
                    roomy_declare::cmd({.name_ = "preflight", .summary_ = "check a palette before a run"}),
                    roomy_declare::cmd({.name_ = "run-reviewed", .summary_ = "run with a reviewed palette"}),
                    roomy_declare::cmd({.name_ = "codex-interactive", .summary_ = "run codex interactively"}))}))});
}();

} // namespace

TEST_CASE("a consumer chooses its own capacity profile and composes every family with many commands of its own", "[commands]") {
  // The default tree has 40 nodes and the families need 33 of them: this one has 42, so only a larger profile holds it.
  STATIC_CHECK(etcli::valid(roomy_tree));
  STATIC_CHECK(roomy_tree.size() > commands::tree_capacities.max_nodes_);
  auto const space = scratch{};
  auto const own   = [](auto& host) {
    return etcli::on<"colours preflight">([&host](auto const& call) -> etcli::handler_result {
      auto invocation = host.open(commands::globals_of(call));
      invocation.out_ << "preflight for " << invocation.principal_ << '\n';
      return {};
    });
  };
  auto const database = (space.path_ / "roomy.db").string();
  auto const entries  = [](auto& host) { return commands::engine_entries(host); };
  auto const status   = run_words<roomy_tree>({"--database", database, "db", "migrate"}, entries, own);
  CHECK(status.code_ == 0);
  auto const said = run_words<roomy_tree>({"--database", database, "--principal", "ada", "colours", "preflight"}, entries, own);
  CHECK(said.code_ == 0);
  CHECK(said.out_ == "preflight for ada\n");
  // The families' own typed values are checked in this tree too.
  auto const bad = run_words<roomy_tree>({"--database", database, "run", "start", "x", "--timeout", "soon"}, entries, own);
  CHECK(bad.code_ == static_cast<int>(commands::exit_code::usage));
}
