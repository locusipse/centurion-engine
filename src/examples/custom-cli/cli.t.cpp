// Runs the custom-cli example as its binary does: the families it composes work, the families it leaves out are
// absent, its own command reads the global options, and an exit code and a parse error are the engine's.
#include <catch2/catch_test_macros.hpp>

import centurion.engine.example.custom_cli.cli;
import std;

namespace {

namespace example = centurion::engine::example::custom_cli;

// A temporary directory removed when the test ends.
struct scratch {
  std::filesystem::path path_ = std::filesystem::temp_directory_path() /
                                std::format("custom-cli-{}", std::chrono::steady_clock::now().time_since_epoch().count());
  scratch() {
    std::filesystem::create_directories(path_);
  }
  scratch(scratch const&)                    = delete;
  auto operator=(scratch const&) -> scratch& = delete;
  ~scratch() {
    auto ignored = std::error_code{};
    std::filesystem::remove_all(path_, ignored);
  }
  [[nodiscard]] auto database() const -> std::string {
    return (path_ / "custom.db").string();
  }
};

struct outcome {
  int         code_{};
  std::string out_;
  std::string err_;
};

auto invoke(scratch const& space, std::vector<std::string> words) -> outcome {
  auto argv = std::vector<std::string>{"custom-cli", "--database", space.database()};
  argv.insert(argv.end(), words.begin(), words.end());
  auto pointers = std::vector<char const*>{};
  for (auto const& word : argv) {
    pointers.push_back(word.c_str());
  }
  auto out  = std::ostringstream{};
  auto err  = std::ostringstream{};
  auto code = example::run(pointers, out, err);
  return {.code_ = code, .out_ = out.str(), .err_ = err.str()};
}

} // namespace

TEST_CASE("custom-cli runs the families it composes and its own command", "[example][custom_cli]") {
  auto const space = scratch{};
  CHECK(invoke(space, {"db", "migrate"}).code_ == 0);
  auto installed = invoke(space, {"bundle", "install", CUSTOM_CLI_BUNDLES});
  INFO(installed.err_);
  REQUIRE(installed.code_ == 0);
  CHECK(installed.out_.starts_with("installed greet@1"));

  CHECK(invoke(space, {"tally"}).out_ == "0 run(s)\n");
  auto const none = invoke(space, {"run", "latest"});
  CHECK(none.code_ == 1);
  CHECK(none.err_ == "error: the principal owns no run\n");
  auto ran = invoke(space, {"run", "start", "greet", "--input", R"({"name":"Ada"})", "--wait", "--timeout", "20"});
  INFO(ran.err_);
  REQUIRE(ran.code_ == 0);
  CHECK(ran.out_.find("completed") != std::string::npos);

  CHECK(invoke(space, {"tally"}).out_ == "1 run(s)\n");

  // `run latest` is the binary's own command in the engine's `run` group, which still has its own commands.
  auto latest = invoke(space, {"run", "latest"});
  REQUIRE(latest.code_ == 0);
  CHECK(latest.out_.size() > 1);
  CHECK(invoke(space, {"run", "show", latest.out_.substr(0, latest.out_.size() - 1)}).code_ == 0);
  CHECK(invoke(space, {"--json", "tally", "--live"}).out_ == "{\"runs\":0}\n");
}

TEST_CASE("custom-cli has only the families its tree declares", "[example][custom_cli]") {
  auto const space = scratch{};
  auto const help  = invoke(space, {"--help"});
  CHECK(help.code_ == 0);
  CHECK(help.out_.find("tally") != std::string::npos);
  CHECK(help.out_.find("bundle") != std::string::npos);
  CHECK(help.out_.find("script") == std::string::npos);
  auto const run_help = invoke(space, {"run", "--help"});
  CHECK(run_help.out_.find("latest") != std::string::npos);
  CHECK(run_help.out_.find("replay") < run_help.out_.find("latest"));
  CHECK(help.out_.find("serve") == std::string::npos);
  auto const missing = invoke(space, {"script", "check", "x.lua"});
  CHECK(missing.code_ == 2);
  CHECK(missing.out_.empty());
}

TEST_CASE("custom-cli keeps the engine's exit codes and typed options", "[example][custom_cli]") {
  auto const space = scratch{};
  auto const group = invoke(space, {"run"});
  CHECK(group.code_ == 2);
  auto const bad_wait = invoke(space, {"--daemon-wait", "soon", "tally"});
  CHECK(bad_wait.code_ == 2);
  CHECK(bad_wait.err_ == "error: invalid value for '--daemon-wait'\n");
  CHECK(invoke(space, {"run", "show", "no-such-run"}).code_ == 1);
}
