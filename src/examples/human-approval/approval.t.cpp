// Runs the human-approval example: the run waits on its question, and a second runtime on the same database
// answers it while the host's scheduler keeps running.
#include <catch2/catch_test_macros.hpp>

import centurion.engine.async;
import centurion.engine.example.human_approval.approval;
import centurion.engine.example.support;
import centurion.engine.runtime;
import centurion.engine.store;
import std;

namespace {

namespace example = centurion::engine::example::human_approval;
namespace support = centurion::engine::example::support;
namespace st      = centurion::engine::store;

auto deploy_with(std::string_view answer) -> std::pair<std::string, st::workflow_run> {
  auto const space    = support::scratch_directory{"human-approval"};
  auto const database = space.path() / "engine.db";
  auto       executor = centurion::engine::async::thread_executor{};
  auto       host     = example::open_host(database, executor);
  REQUIRE(host.has_value());
  auto run = example::start_deploy(*host, "1.4.0");
  REQUIRE(run.has_value());
  REQUIRE(host->start().has_value());
  auto const asked = example::answer_question(database, run->id_, answer, std::chrono::seconds{10});
  REQUIRE(asked.has_value());
  auto const settled = support::settle(*host, run->id_);
  REQUIRE(host->stop().has_value());
  REQUIRE(settled.has_value());
  return {*asked, *settled};
}

} // namespace

TEST_CASE("human-approval deploys once the question is approved", "[example][human_approval]") {
  auto const [asked, run] = deploy_with("approve");
  CHECK(asked == "Deploy app-1.4.0.tar?");
  CHECK(run.status_ == st::run_status::completed);
  CHECK(run.result_json_ == R"({"artifact":"app-1.4.0.tar","at":"staging","status":"deployed"})");
}

TEST_CASE("human-approval stops without deploying when the question is rejected", "[example][human_approval]") {
  auto const [asked, run] = deploy_with("reject");
  CHECK(run.status_ == st::run_status::completed);
  CHECK(run.result_json_ == R"({"artifact":"app-1.4.0.tar","status":"rejected"})");
}

TEST_CASE("human-approval refuses an answer from a principal that doesn't own the run", "[example][human_approval]") {
  auto const space    = support::scratch_directory{"human-approval"};
  auto const database = space.path() / "engine.db";
  auto       executor = centurion::engine::async::thread_executor{};
  auto       host     = example::open_host(database, executor);
  REQUIRE(host.has_value());
  auto run = example::start_deploy(*host, "1.4.0");
  REQUIRE(run.has_value());
  auto const waiting = host->run_until_settled(run->id_, std::chrono::seconds{10}); // settles in waiting_user
  REQUIRE(waiting.has_value());

  auto stranger = centurion::engine::runtime::runtime::open({.database_ = {.path_ = database}});
  REQUIRE(stranger.has_value());
  // Someone else's questions aren't listed, and answering one by id is refused.
  auto const listed = support::pending_interactions(*stranger, "mallory");
  REQUIRE(listed.has_value());
  CHECK(listed->empty());
  auto const mine = support::pending_interactions(*stranger, "local");
  REQUIRE(mine.has_value());
  REQUIRE(mine->size() == 1);
  CHECK_FALSE(support::answer_interaction(*stranger, "mallory", mine->front().id_, "approve").has_value());
}
