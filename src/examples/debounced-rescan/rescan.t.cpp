// Runs the debounced-rescan example: bursts of `photos.added` signals become one scan each, a quiet window ends a
// burst, and the run replays from its recorded receives (ADR-0022).
#include <catch2/catch_test_macros.hpp>

import centurion.engine.async;
import centurion.engine.example.debounced_rescan.rescan;
import centurion.engine.example.support;
import centurion.engine.runtime;
import centurion.engine.scheduler;
import centurion.engine.store;
import centurion.engine.workflow;
import std;

namespace {

namespace example = centurion::engine::example;
namespace rt      = centurion::engine::runtime;
namespace sc      = centurion::engine::scheduler;
namespace st      = centurion::engine::store;
namespace wf      = centurion::engine::workflow;

struct fixture {
  std::shared_ptr<example::debounced_rescan::scan_log> log_ = std::make_shared<example::debounced_rescan::scan_log>();
  centurion::engine::async::thread_executor            executor_;
  rt::runtime                                          host_;
  std::string                                          run_id_;

  explicit fixture(int bursts, int quiet_ms = 50) : host_(open(log_, executor_)) {
    auto source = example::support::read_text(example::debounced_rescan::workflow_file());
    REQUIRE(source.has_value());
    auto started = rt::start_script_run(
        host_, rt::script_start{.source_         = std::move(*source),
                                .name_           = "rescan",
                                .engine_version_ = "lua-5.5-v9",
                                .input_json_     = std::format(R"({{"bursts":{},"quiet_ms":{}}})", bursts, quiet_ms),
                                .principal_      = "local"});
    REQUIRE(started.has_value());
    run_id_ = started->id_;
  }

  static auto open(std::shared_ptr<example::debounced_rescan::scan_log> const& log, centurion::engine::async::executor& on)
      -> rt::runtime {
    auto registry = example::support::make_registry(example::debounced_rescan::activities(log), on);
    REQUIRE(registry.has_value());
    auto opened = rt::runtime::open({.database_ = {.path_ = ":memory:"}, .extensions_ = *registry});
    REQUIRE(opened.has_value());
    return std::move(*opened);
  }

  auto drive() -> sc::wait_outcome {
    auto waited = host_.run_until_settled(run_id_, std::chrono::seconds{30});
    REQUIRE(waited.has_value());
    return waited->outcome_;
  }

  auto send(std::vector<int> const& photos) -> std::size_t {
    auto delivered = example::debounced_rescan::send_photos(host_, run_id_, photos);
    REQUIRE(delivered.has_value());
    return *delivered;
  }

  auto run() -> st::workflow_run {
    auto found = host_.workflows().run(run_id_);
    REQUIRE(found.has_value());
    REQUIRE(found->has_value());
    return **found;
  }
};

} // namespace

TEST_CASE("each burst of photos becomes one scan once the inbox goes quiet", "[example][debounced-rescan]") {
  fixture test(2);
  // No photos yet: the run waits, holding nothing.
  CHECK(test.drive() == sc::wait_outcome::blocked);
  CHECK(test.run().status_ == st::run_status::waiting_signal);

  // The first photo goes straight to the waiting receive; the others queue for the receives that follow.
  CHECK(test.send({1, 2, 3}) == 1U);
  CHECK(test.drive() == sc::wait_outcome::blocked);
  CHECK(test.send({4, 5}) == 1U);
  REQUIRE(test.drive() == sc::wait_outcome::settled);

  auto const finished = test.run();
  INFO(finished.error_json_.value_or(""));
  REQUIRE(finished.status_ == st::run_status::completed);
  CHECK(finished.result_json_ == std::optional<std::string>{R"({"scans":[3,2]})"});
  CHECK(test.log_->scans_ == std::vector<std::vector<int>>{{1, 2, 3}, {4, 5}});

  // Replay takes the same photos from the recorded receives, timeouts included.
  auto const replayed = test.host_.replay(test.run_id_);
  REQUIRE(replayed.has_value());
  CHECK(replayed->verdict_ == wf::replay_verdict::consistent);
}

TEST_CASE("a webhook that retries a photo doesn't scan it twice", "[example][debounced-rescan]") {
  fixture test(1);
  CHECK(test.drive() == sc::wait_outcome::blocked);
  // The burst is sent twice under the same keys: the retries replay the first sends, outcomes included (photo 7 was
  // taken by the waiting receive, photo 8 queued), and add nothing to the inbox.
  CHECK(test.send({7, 8}) == 1U);
  CHECK(test.send({7, 8}) == 1U);
  auto const inbox = test.host_.workflows().signals(test.run_id_);
  REQUIRE(inbox.has_value());
  CHECK(inbox->size() == 2U);
  REQUIRE(test.drive() == sc::wait_outcome::settled);
  CHECK(test.run().result_json_ == std::optional<std::string>{R"({"scans":[2]})"});
  CHECK(test.log_->scans_ == std::vector<std::vector<int>>{{7, 8}});
}
