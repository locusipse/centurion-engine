// Runs the at-most-once example, crashing its process at each point of the send: the message is never sent
// twice; recovery accepts a send whose outcome was recorded and parks every other.
#include <catch2/catch_test_macros.hpp>

import centurion.engine.example.support;
import std;

namespace {

namespace support = centurion::engine::example::support;

constexpr int parked = 3;

auto lines(std::filesystem::path const& file) -> std::vector<std::string> {
  auto in    = std::ifstream(file);
  auto found = std::vector<std::string>{};
  for (auto line = std::string{}; std::getline(in, line);) {
    found.push_back(line);
  }
  return found;
}

struct trial {
  support::scratch_directory space{"at-most-once"};
  std::string                database = (space.path() / "engine.db").string();
  std::filesystem::path      outbox   = space.path() / "outbox";

  auto run(std::optional<std::string_view> crash_at = std::nullopt) const -> int {
    return support::run_process(EXAMPLE_BINARY, {database, outbox.string(), "4000"}, crash_at);
  }
};

auto const sent_once = std::vector<std::string>{"to ada: build finished"};

} // namespace

TEST_CASE("at-most-once sends once when nothing crashes", "[example][at_most_once]") {
  auto const at = trial{};
  CHECK(at.run() == 0);
  CHECK(lines(at.outbox) == sent_once);
}

TEST_CASE("at-most-once parks a send that crashed before declaring its intent, though nothing was sent",
          "[example][at_most_once]") {
  auto const at = trial{};
  CHECK(at.run("before-intent") == support::crash_status);
  CHECK(lines(at.outbox).empty());
  // No intent committed, so the evidence proves nothing was sent, and `extension::reconcile` decides `retry`.
  // But the worker marks every attempt `dispatched` before its handler runs, and recovery acts only on proven
  // outcomes, so the send is parked like an ambiguous one. This pins today's behaviour (docs/use-cases.md).
  CHECK(at.run() == parked);
  CHECK(lines(at.outbox).empty());
}

TEST_CASE("at-most-once accepts a send whose outcome was recorded, without sending again", "[example][at_most_once]") {
  auto const at = trial{};
  CHECK(at.run("after-evidence") == support::crash_status);
  CHECK(lines(at.outbox) == sent_once);
  // Terminal evidence proves the send: recovery accepts it as the activity's result.
  CHECK(at.run() == 0);
  CHECK(lines(at.outbox) == sent_once);
}

TEST_CASE("at-most-once parks a send whose outcome is unknown, and never sends it again", "[example][at_most_once]") {
  auto const at = trial{};
  CHECK(at.run("after-send") == support::crash_status);
  CHECK(lines(at.outbox) == sent_once);
  // An intent without an outcome: the message may or may not have gone out, so the engine parks the send.
  CHECK(at.run() == parked);
  CHECK(at.run() == parked);
  CHECK(lines(at.outbox) == sent_once);
}
