// Runs the shared-daemon example as real processes: one daemon, and callers that start and control runs as
// different principals with the stock `centurion-workflow` binary, all over one database file.
#include <catch2/catch_test_macros.hpp>

#include <unistd.h>

import centurion.engine.example.shared_daemon.daemon;
import centurion.engine.example.support;
import centurion.engine.client;
import centurion.engine.transport;
import centurion.engine.wire;
import std;

namespace {

namespace example = centurion::engine::example::shared_daemon;
namespace support = centurion::engine::example::support;

constexpr auto patience = std::chrono::seconds{20};

// One caller: a `centurion-workflow` process acting as @p principal.
struct caller {
  std::string database_;
  std::string principal_;

  [[nodiscard]] auto run(std::vector<std::string> command) const -> support::process_output {
    auto arguments = std::vector<std::string>{"--database", database_, "--principal", principal_, "--json"};
    arguments.insert(arguments.end(), command.begin(), command.end());
    return support::capture_process(CENTURION_WORKFLOW, arguments);
  }

  [[nodiscard]] auto start(std::string_view image) const -> std::string {
    auto const started = run({"run", "start", "render", "--input", std::format(R"({{"image":"{}"}})", image)});
    REQUIRE(started.status_ == 0);
    auto id = support::member<std::string>(started.out_, "id");
    REQUIRE(id.has_value());
    return *id;
  }

  [[nodiscard]] auto status(std::string_view run_id) const -> std::string {
    return support::member<std::string>(run({"run", "show", std::string(run_id)}).out_, "status").value_or("");
  }

  [[nodiscard]] auto wait_until(std::string_view run_id, std::string_view status) const -> bool {
    auto const deadline = std::chrono::steady_clock::now() + patience;
    while (std::chrono::steady_clock::now() < deadline) {
      if (this->status(run_id) == status) {
        return true;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds{100});
    }
    return false;
  }
};

auto wait_for_file(std::filesystem::path const& file) -> bool {
  auto const deadline = std::chrono::steady_clock::now() + patience;
  while (!std::filesystem::exists(file)) {
    if (std::chrono::steady_clock::now() > deadline) {
      return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds{50});
  }
  return true;
}

} // namespace

TEST_CASE("shared-daemon runs what callers in other processes start, each as its own principal", "[example][shared_daemon]") {
  auto const space    = support::scratch_directory{"shared-daemon"};
  auto const database = (space.path() / "engine.db").string();
  auto       daemon   = support::background_process{EXAMPLE_BINARY, {database, "200"}};
  REQUIRE(daemon.started());
  REQUIRE(wait_for_file(example::ready_file(database)));

  auto const alice = caller{database, "alice"};
  auto const bob   = caller{database, "bob"};

  // Two callers start three runs each, at the same time, from six processes.
  auto ids = std::vector<std::string>(6);
  {
    auto starters = std::vector<std::jthread>{};
    for (auto index = std::size_t{0}; index < ids.size(); ++index) {
      starters.emplace_back([&, index] {
        auto const& who = index % 2 == 0 ? alice : bob;
        ids[index]      = who.start(std::format("{}-{}", who.principal_, index));
      });
    }
  }
  for (auto index = std::size_t{0}; index < ids.size(); ++index) {
    auto const& who = index % 2 == 0 ? alice : bob;
    INFO(ids[index]);
    CHECK(who.wait_until(ids[index], "completed"));
    auto const shown = who.run({"run", "show", ids[index]}).out_;
    CHECK(shown.find(std::format(R"("image":"{}-{}")", who.principal_, index)) != std::string::npos);
  }
  CHECK(daemon.stop() == 0);
}

TEST_CASE("shared-daemon lets a run's owner cancel it, and refuses anyone else", "[example][shared_daemon]") {
  auto const space    = support::scratch_directory{"shared-daemon"};
  auto const database = (space.path() / "engine.db").string();
  auto       daemon   = support::background_process{EXAMPLE_BINARY, {database, "30000"}}; // a long render
  REQUIRE(daemon.started());
  REQUIRE(wait_for_file(example::ready_file(database)));

  auto const alice = caller{database, "alice"};
  auto const bob   = caller{database, "bob"};
  auto const run   = alice.start("panorama");
  REQUIRE(alice.wait_until(run, "waiting_activity"));

  CHECK(bob.run({"run", "cancel", run}).status_ == 1); // not bob's run
  CHECK(alice.status(run) == "waiting_activity");
  CHECK(alice.run({"run", "cancel", run}).status_ == 0);
  CHECK(alice.wait_until(run, "cancelled"));
  CHECK(daemon.stop() == 0);
}

TEST_CASE("shared-daemon picks up runs started while it was down", "[example][shared_daemon]") {
  auto const space    = support::scratch_directory{"shared-daemon"};
  auto const database = (space.path() / "engine.db").string();
  {
    auto daemon = support::background_process{EXAMPLE_BINARY, {database, "100"}};
    REQUIRE(wait_for_file(example::ready_file(database))); // installs the bundle
    CHECK(daemon.stop() == 0);
  }
  auto const alice = caller{database, "alice"};
  auto const run   = alice.start("night");
  std::this_thread::sleep_for(std::chrono::milliseconds{300});
  CHECK(alice.status(run) == "pending");

  auto daemon = support::background_process{EXAMPLE_BINARY, {database, "100"}};
  REQUIRE(wait_for_file(example::ready_file(database)));
  CHECK(alice.wait_until(run, "completed"));
  CHECK(daemon.stop() == 0);
}

TEST_CASE("shared-daemon lets a run's owner follow it over the socket, and no one else", "[example][shared_daemon][socket]") {
  namespace client    = centurion::engine::client;
  namespace transport = centurion::engine::transport;
  namespace wire      = centurion::engine::wire;
  // A short directory: socket paths are limited to 103 bytes.
  auto pattern = std::string{"/tmp/esd-XXXXXX"};
  REQUIRE(::mkdtemp(pattern.data()) != nullptr);
  auto const directory = std::filesystem::path{pattern};
  auto const database  = (directory / "engine.db").string();
  {
    auto daemon = support::background_process{EXAMPLE_BINARY, {database, "200"}};
    REQUIRE(daemon.started());
    REQUIRE(wait_for_file(example::ready_file(database)));

    // Over the socket a caller is unix:<uid>:<scope>, so the run is started as that principal. A script run is owned by
    // whoever starts it; the bundle's own Lua is the script.
    auto const carol   = caller{database, std::format("unix:{}:carol", ::geteuid())};
    auto const started = carol.run({"script", "run", std::string{EXAMPLE_DIR} + "/bundles/render/main.lua", "--engine-version",
                                    "lua-5.5-v5", "--input", R"({"image":"lighthouse"})"});
    INFO(started.out_);
    REQUIRE(started.status_ == 0);
    auto const run = support::member<std::string>(started.out_, "id");
    REQUIRE(run.has_value());

    auto const socket = transport::socket_path(database);
    auto       dave   = client::connection::open(
        socket, {.scope_ = "dave", .client_ = "shared-daemon-test", .timeout_ = std::chrono::seconds{5}});
    REQUIRE(dave.has_value());
    auto refused = dave->follow(*run, 0, true, [](std::string_view) { return true; });
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().code() == client::error_code::not_found);

    auto owner = client::connection::open(
        socket, {.scope_ = "carol", .client_ = "shared-daemon-test", .timeout_ = std::chrono::seconds{5}});
    REQUIRE(owner.has_value());
    auto types = std::vector<std::string>{};
    auto ended = owner->follow(
        *run, 0, true,
        [&](std::string_view event) {
          types.push_back(support::member<std::string>(std::string{event}, "type").value_or(""));
          return true;
        },
        patience);
    REQUIRE(ended.has_value());
    CHECK(ended->reason_ == wire::end_reason::terminal);
    CHECK(std::ranges::contains(types, "workflow.completed"));
    auto got = owner->call("run.get", std::format(R"({{"run_id":"{}"}})", *run));
    REQUIRE(got.has_value());
    CHECK(got->contains(R"("image":"lighthouse")"));
    CHECK(got->contains("rendered_by"));
    CHECK(daemon.stop() == 0);
  }
  auto ignored = std::error_code{};
  std::filesystem::remove_all(directory, ignored);
}
