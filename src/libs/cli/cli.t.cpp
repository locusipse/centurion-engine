// Verifies the command tree: dispatch by path, positionals, options and defaults, switches, global
// options before and after the command words, help, usage errors, and refused registrations.
#include <catch2/catch_test_macros.hpp>

import centurion.engine.cli;
import std;

namespace {

namespace cli = centurion::engine::cli;

struct outcome {
  int         code_{};
  std::string out_;
  std::string err_;
};

auto invoke(cli::application const& application, std::vector<std::string> words) -> outcome {
  words.insert(words.begin(), "tool");
  std::vector<char const*> pointers;
  for (auto const& word : words) {
    pointers.push_back(word.c_str());
  }
  std::ostringstream out;
  std::ostringstream err;
  auto const         code = application.run(pointers, out, err);
  return outcome{.code_ = code, .out_ = out.str(), .err_ = err.str()};
}

// Echoes what the handler received, so a case can assert on parsing alone.
auto echo(cli::arguments const& args, cli::streams& io) -> int {
  for (auto const* name : {"target", "name", "mode", "home"}) {
    if (auto value = args.value(name)) {
      io.out_ << name << '=' << *value << ';';
    }
  }
  if (args.flag("force")) {
    io.out_ << "force;";
  }
  if (args.flag("json")) {
    io.out_ << "json;";
  }
  return 7;
}

auto sample() -> cli::application {
  cli::application application("tool", "a test tool");
  REQUIRE(application.add_global({.name_ = "home", .help_ = "home directory", .default_ = "/h"}).has_value());
  REQUIRE(application.add_global({.name_ = "json", .help_ = "machine output", .flag_ = true}).has_value());
  REQUIRE(application
              .add(cli::command{.path_        = {"thing", "make"},
                                .help_        = "make a thing",
                                .positionals_ = {{.name_ = "target", .help_ = "what"}},
                                .options_     = {{.name_ = "name", .help_ = "its name"},
                                                 {.name_ = "mode", .help_ = "how", .default_ = "fast"},
                                                 {.name_ = "force", .help_ = "even so", .flag_ = true}},
                                .handler_     = echo})
              .has_value());
  REQUIRE(application.add(cli::command{.path_ = {"ping"}, .help_ = "answer", .handler_ = echo}).has_value());
  application.describe({"thing"}, "things");
  return application;
}

} // namespace

TEST_CASE("a command receives its positionals, options, defaults and switches", "[cli]") {
  auto const application = sample();
  auto       made        = invoke(application, {"thing", "make", "x", "--name", "n", "--force"});
  CHECK(made.code_ == 7);
  CHECK(made.out_ == "target=x;name=n;mode=fast;home=/h;force;");
  CHECK(invoke(application, {"ping"}).out_ == "home=/h;");
}

TEST_CASE("global options are accepted before and after the command words", "[cli]") {
  auto const application = sample();
  CHECK(invoke(application, {"--home", "/a", "--json", "ping"}).out_ == "home=/a;json;");
  CHECK(invoke(application, {"thing", "make", "x", "--home", "/b"}).out_ == "target=x;mode=fast;home=/b;");
}

TEST_CASE("help prints every described group, and usage errors exit 2", "[cli]") {
  auto const application = sample();
  auto       help        = invoke(application, {"--help"});
  CHECK(help.code_ == cli::exit_help);
  CHECK(help.out_.find("thing") != std::string::npos);
  CHECK(help.out_.find("things") != std::string::npos);
  CHECK(help.out_.find("ping") != std::string::npos);
  CHECK(invoke(application, {}).code_ == cli::exit_usage);
  CHECK(invoke(application, {"thing"}).code_ == cli::exit_usage);
  CHECK(invoke(application, {"thing", "make"}).code_ == cli::exit_usage);
  CHECK(invoke(application, {"nope"}).code_ == cli::exit_usage);
  CHECK(invoke(application, {"ping", "--unknown"}).code_ == cli::exit_usage);
}

TEST_CASE("duplicate and incomplete registrations are refused", "[cli]") {
  auto application = sample();
  CHECK_FALSE(application.add(cli::command{.path_ = {"ping"}, .help_ = "again", .handler_ = echo}).has_value());
  CHECK_FALSE(application.add(cli::command{.path_ = {}, .help_ = "no path", .handler_ = echo}).has_value());
  CHECK_FALSE(application.add(cli::command{.path_ = {"bare"}, .help_ = "no handler"}).has_value());
  CHECK_FALSE(application.add_global({.name_ = "home", .help_ = "again"}).has_value());
}

TEST_CASE("a throwing handler exits 1 with its message", "[cli]") {
  cli::application application("tool", "test");
  REQUIRE(application
              .add(cli::command{.path_    = {"boom"},
                                .help_    = "throws",
                                .handler_ = [](cli::arguments const&, cli::streams&) -> int { throw std::runtime_error("bad"); }})
              .has_value());
  auto thrown = invoke(application, {"boom"});
  CHECK(thrown.code_ == 1);
  CHECK(thrown.err_ == "error: bad\n");
}

TEST_CASE("a command may also be the group of longer commands, added in either order", "[cli]") {
  for (auto const leaf_first : {true, false}) {
    cli::application application("tool", "test");
    auto const       parent = cli::command{.path_    = {"serve"},
                                           .help_    = "serve",
                                           .options_ = {{.name_ = "mode", .help_ = "how"}},
                                           .handler_ = [](cli::arguments const& args, cli::streams& io) {
                                       io.out_ << "serve " << args.value("mode").value_or("-");
                                       return 3;
                                           }};
    auto const       child  = cli::command{.path_        = {"serve", "stop"},
                                           .help_        = "stop",
                                           .positionals_ = {{.name_ = "target", .help_ = "what", .required_ = false}},
                                           .handler_     = [](cli::arguments const& args, cli::streams& io) {
                                      io.out_ << "stop " << args.value("target").value_or("-") << ' '
                                              << args.value("home").value_or("-");
                                      return 4;
                                           }};
    REQUIRE(application.add_global({.name_ = "home", .help_ = "home directory"}).has_value());
    REQUIRE(application.add(leaf_first ? parent : child).has_value());
    REQUIRE(application.add(leaf_first ? child : parent).has_value());
    auto const served = invoke(application, {"serve", "--mode", "m"});
    CHECK(served.code_ == 3);
    CHECK(served.out_ == "serve m");
    auto const stopped = invoke(application, {"serve", "stop", "--home", "/x"});
    CHECK(stopped.code_ == 4);
    CHECK(stopped.out_ == "stop - /x");
    CHECK(invoke(application, {"--home", "/y", "serve", "stop", "t"}).out_ == "stop t /y");
    CHECK(invoke(application, {"serve", "--help"}).out_.find("stop") != std::string::npos);
  }
}
