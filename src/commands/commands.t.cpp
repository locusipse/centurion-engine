// The command families as a consumer binary uses them (ADR-0025): its own global defaults, only the families it
// chooses, and its own commands beside them.
#include <catch2/catch_test_macros.hpp>

import centurion.engine.cli;
import centurion.engine.commands;
import centurion.engine.runtime;
import std;

namespace {

namespace cli      = centurion::engine::cli;
namespace commands = centurion::engine::commands;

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

auto run_app(cli::application const& application, std::vector<std::string> words) -> outcome {
  words.insert(words.begin(), "consumer");
  auto pointers = std::vector<char const*>{};
  for (auto const& word : words) {
    pointers.push_back(word.c_str());
  }
  auto out  = std::ostringstream{};
  auto err  = std::ostringstream{};
  auto code = application.run(pointers, out, err);
  return {.code_ = code, .out_ = out.str(), .err_ = err.str()};
}

// A consumer binary with only the families in @p families.
auto consumer(commands::global_defaults const& defaults, std::span<commands::family const> families) -> cli::application {
  auto application = cli::application("consumer", "a consumer binary");
  REQUIRE(commands::add_globals(application, defaults).has_value());
  REQUIRE(commands::add_commands(application, centurion::engine::runtime::runtime_options{}, families).has_value());
  return application;
}

} // namespace

TEST_CASE("a consumer's database variable names the database its commands open", "[commands]") {
  auto const space    = scratch{};
  auto const database = space.path_ / "consumer.db";
  REQUIRE(::setenv("ENGINE_COMMANDS_TEST_DATABASE", database.c_str(), 1) == 0);
  auto const families = std::array{commands::family::db};
  auto const application =
      consumer({.database_variable_ = "ENGINE_COMMANDS_TEST_DATABASE", .database_file_ = "unused.db"}, families);
  auto const migrated = run_app(application, {"db", "migrate"});
  ::unsetenv("ENGINE_COMMANDS_TEST_DATABASE");
  INFO(migrated.out_ << migrated.err_);
  CHECK(migrated.code_ == 0);
  CHECK(std::filesystem::exists(database));
}

TEST_CASE("a consumer gets only the families it adds", "[commands]") {
  auto const space    = scratch{};
  auto const families = std::array{commands::family::db};
  auto const application =
      consumer({.database_variable_ = {}, .database_file_ = (space.path_ / "only-db.db").string()}, families);
  CHECK(run_app(application, {"db", "status"}).code_ == 0);
  CHECK(run_app(application, {"run", "list"}).code_ == cli::exit_usage);
}

TEST_CASE("a consumer's own command can't take a family's path", "[commands]") {
  auto application = cli::application("consumer", "a consumer binary");
  REQUIRE(commands::add_globals(application, commands::centurion_workflow_defaults).has_value());
  REQUIRE(application
              .add(cli::command{.path_    = {"run", "list"},
                                .help_    = "the consumer's own",
                                .handler_ = [](cli::arguments const&, cli::streams&) { return 0; }})
              .has_value());
  CHECK_FALSE(commands::add_commands(application, centurion::engine::runtime::runtime_options{}).has_value());
}
