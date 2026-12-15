// Starting centurion-workflow's daemon on demand through the client (ADR-0026, "Starting on demand"): the built binary
// is started detached, joined, and stopped again, and clients that race start exactly one daemon. Every daemon a test
// starts is stopped before the test ends, and has a short cooldown, so a failed test leaves none behind for long.
#include <catch2/catch_test_macros.hpp>
#include <unistd.h>

import centurion.engine.client;
import centurion.engine.cmd.centurion_workflow.application;
import centurion.engine.commands;
import centurion.engine.json;
import centurion.engine.runtime;
import centurion.engine.transport;
import std;

namespace {

namespace client    = centurion::engine::client;
namespace json      = centurion::engine::json;
namespace transport = centurion::engine::transport;

using namespace std::chrono_literals;

// A short directory: socket paths are limited to 103 bytes.
class scratch {
  std::filesystem::path _path;

public:
  scratch() {
    auto pattern = std::string{"/tmp/ceod-XXXXXX"};
    REQUIRE(::mkdtemp(pattern.data()) != nullptr);
    _path = pattern;
  }
  ~scratch() {
    auto ignored = std::error_code{};
    std::filesystem::remove_all(_path, ignored);
  }
  scratch(scratch const&)                    = delete;
  auto operator=(scratch const&) -> scratch& = delete;

  [[nodiscard]] auto database() const -> std::filesystem::path {
    return _path / "engine.db";
  }
};

// The first time the system runs a freshly linked binary it checks it first, and for a binary this large that takes
// longer than the daemon's start wait. Run it once to completion before a test counts that wait.
auto warm_binary() -> void {
  static auto const warmed = std::system(std::format("'{}' --help > /dev/null 2>&1", CENTURION_WORKFLOW_BINARY).c_str());
  static_cast<void>(warmed);
}

auto on_demand(std::filesystem::path const& database) -> client::start_options {
  warm_binary();
  return client::start_options{.database_  = database,
                               .command_   = {CENTURION_WORKFLOW_BINARY, "serve"},
                               .idle_exit_ = 2s,
                               .wait_      = 10s,
                               .server_    = {},
                               .contracts_ = {},
                               .connect_   = {.scope_ = "default", .client_ = "on-demand-test", .timeout_ = 5s}};
}

auto status_of(client::connection& joined) -> std::pair<std::int64_t, std::string> {
  auto status = joined.call("daemon.status");
  REQUIRE(status.has_value());
  auto document = json::document::parse(*status);
  REQUIRE(document.has_value());
  auto pid  = document->at_key("pid").and_then([](json::value found) { return found.get<std::int64_t>(); });
  auto mode = document->at_key("mode").and_then([](json::value found) { return found.get<std::string_view>(); });
  REQUIRE(pid.has_value());
  REQUIRE(mode.has_value());
  return {*pid, std::string{*mode}};
}

// Stops the daemon and waits until it has exited, which releases its lock.
auto stop(client::connection& joined, std::filesystem::path const& database) -> void {
  auto stopped = joined.call("daemon.stop");
  REQUIRE(stopped.has_value());
  auto const deadline = std::chrono::steady_clock::now() + 20s;
  while (transport::served_by(database).has_value() && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(20ms);
  }
  REQUIRE_FALSE(transport::served_by(database).has_value());
}

} // namespace

TEST_CASE("start_or_join starts the daemon detached when none serves, and joins it after (ADR-0026)", "[cli][on-demand]") {
  scratch    space;
  auto const database = space.database();
  REQUIRE_FALSE(transport::served_by(database).has_value());

  auto first = client::start_or_join(on_demand(database));
  REQUIRE(first.has_value());
  CHECK(first->welcome().server_.starts_with("centurion-engine "));
  auto const [pid, mode] = status_of(*first);
  CHECK(pid != ::getpid());
  CHECK(mode == "on_demand");
  CHECK(transport::served_by(database) == std::optional<int>{static_cast<int>(pid)});
  // The daemon logs beside the database.
  CHECK(std::filesystem::exists(client::daemon_log(database)));

  // A second client joins the same daemon.
  auto second = client::start_or_join(on_demand(database));
  REQUIRE(second.has_value());
  CHECK(status_of(*second).first == pid);

  // Compatibility: the daemon names itself, and a client expecting another binary refuses to join it.
  auto expecting        = on_demand(database);
  expecting.server_     = "centurion 9.9.9";
  auto const mismatched = client::start_or_join(expecting);
  REQUIRE_FALSE(mismatched.has_value());
  CHECK(mismatched.error().code() == client::error_code::conflict);
  CHECK(status_of(*second).first == pid);

  stop(*first, database);
  CHECK_FALSE(std::filesystem::exists(client::daemon_socket(database)));
}

TEST_CASE("a client that finds the daemon retiring waits for it to go and starts the next (ADR-0026)", "[cli][on-demand]") {
  scratch    space;
  auto const database = space.database();
  auto       first    = client::start_or_join(on_demand(database));
  REQUIRE(first.has_value());
  auto const old_pid = status_of(*first).first;

  // Stop without waiting: the socket goes at once, the lock only when the old daemon exits.
  REQUIRE(first->call("daemon.stop").has_value());
  auto next = client::start_or_join(on_demand(database));
  REQUIRE(next.has_value());
  auto const new_pid = status_of(*next).first;
  CHECK(new_pid != old_pid);
  CHECK(transport::served_by(database) == std::optional<int>{static_cast<int>(new_pid)});

  stop(*next, database);
}

TEST_CASE("clients that race to start a daemon all join the one that takes the lock (ADR-0026)", "[cli][on-demand]") {
  scratch        space;
  auto const     database = space.database();
  constexpr auto racers   = std::size_t{6};

  auto gate   = std::latch{racers};
  auto joined = std::vector<std::future<std::expected<client::connection, client::error>>>{};
  for (auto racer = std::size_t{}; racer < racers; ++racer) {
    joined.push_back(std::async(std::launch::async, [&gate, &database] {
      gate.arrive_and_wait();
      return client::start_or_join(on_demand(database));
    }));
  }
  auto connections = std::vector<client::connection>{};
  for (auto& racer : joined) {
    auto result = racer.get();
    REQUIRE(result.has_value());
    connections.push_back(std::move(*result));
  }
  auto pids = std::set<std::int64_t>{};
  for (auto& connection : connections) {
    pids.insert(status_of(connection).first);
  }
  REQUIRE(pids.size() == 1);
  CHECK(transport::served_by(database) == std::optional<int>{static_cast<int>(*pids.begin())});

  stop(connections.front(), database);
  // The daemons that lost the race exited at once: nothing else holds the lock, and no socket is left.
  CHECK_FALSE(std::filesystem::exists(client::daemon_socket(database)));
}

namespace {

struct outcome {
  int         code_{};
  std::string out_;
  std::string err_;
};

// Runs centurion-workflow in this process, with the built binary as the daemon it starts on demand.
auto invoke(std::filesystem::path const& database, std::vector<std::string> words, std::string server = {}) -> outcome {
  auto const defaults = centurion::engine::commands::daemon_defaults{
      .command_ = {CENTURION_WORKFLOW_BINARY, "serve"}, .idle_exit_ = 2s, .server_ = std::move(server)};
  auto argv = std::vector<std::string>{"centurion-workflow", "--database", database.string()};
  argv.insert(argv.end(), words.begin(), words.end());
  auto pointers = std::vector<char const*>{};
  for (auto const& word : argv) {
    pointers.push_back(word.c_str());
  }
  auto out  = std::ostringstream{};
  auto err  = std::ostringstream{};
  auto code = centurion::engine::cmd::centurion_workflow::run(pointers, centurion::engine::runtime::runtime_options{}, out, err,
                                                              defaults);
  return {.code_ = code, .out_ = out.str(), .err_ = err.str()};
}

} // namespace

TEST_CASE("daemon mode auto starts a daemon on demand, goes through it, and serve stop stops it (ADR-0026)",
          "[cli][on-demand][daemon-mode]") {
  scratch    space;
  auto const database = space.database();
  auto const script   = database.parent_path() / "echo.lua";
  std::ofstream(script) << "return workflow.complete(workflow.input())";

  // join, the default, runs in-process when no daemon serves the database, and starts none.
  auto joined = invoke(database, {"script", "run", script.string(), "--input", R"({"n":1})", "--wait", "--timeout", "20"});
  INFO(joined.err_);
  CHECK(joined.code_ == 0);
  CHECK_FALSE(transport::served_by(database).has_value());

  auto started = invoke(
      database, {"--daemon", "auto", "script", "run", script.string(), "--input", R"({"n":2})", "--wait", "--timeout", "20"});
  INFO(started.err_);
  CHECK(started.code_ == 0);
  CHECK(started.out_.find(R"(result: {"n":2})") != std::string::npos);
  auto const pid = transport::served_by(database);
  REQUIRE(pid.has_value());
  CHECK(*pid != ::getpid());

  auto status = invoke(database, {"serve", "status"});
  CHECK(status.out_.starts_with(std::format("pid {}  centurion-engine ", *pid)));
  CHECK(status.out_.find("on_demand (idle exit 2000ms)") != std::string::npos);

  // A daemon that is not the binary's own is refused, and left alone.
  auto other = invoke(database, {"--daemon", "auto", "script", "run", script.string()}, "centurion 9.9.9");
  CHECK(other.code_ == 1);
  CHECK(other.err_.starts_with("error: conflict: "));
  CHECK(transport::served_by(database) == pid);

  auto stopped = invoke(database, {"serve", "stop"});
  INFO(stopped.err_);
  CHECK(stopped.code_ == 0);
  CHECK(stopped.out_ == std::format("stopped pid {}\n", *pid));
  CHECK_FALSE(transport::served_by(database).has_value());
}
