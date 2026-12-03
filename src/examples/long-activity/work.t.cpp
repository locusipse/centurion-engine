// Runs the long-activity example: heartbeats keep an attempt's lease for as long as it works, and the
// engine refuses heartbeats that would come later than the lease expires.
#include <catch2/catch_test_macros.hpp>

import centurion.engine.async;
import centurion.engine.example.long_activity.work;
import centurion.engine.store;
import std;

namespace {

namespace example = centurion::engine::example::long_activity;
namespace st      = centurion::engine::store;

} // namespace

TEST_CASE("long-activity keeps one attempt's lease for longer than the lease lasts", "[example][long_activity]") {
  auto attempts = std::make_shared<std::atomic<int>>(0);
  auto executor = centurion::engine::async::thread_executor{};
  auto host     = example::open_runtime({.lease_ = std::chrono::milliseconds{500}, .heartbeat_ = std::chrono::milliseconds{100}},
                                        executor, attempts);
  REQUIRE(host.has_value());
  auto const started = std::chrono::steady_clock::now();
  auto const run     = example::work(*host, std::chrono::milliseconds{2000}); // four lease lengths
  REQUIRE(run.has_value());
  CHECK(std::chrono::steady_clock::now() - started >= std::chrono::milliseconds{2000});
  CHECK(run->status_ == st::run_status::completed);
  CHECK(run->result_json_ == R"({"attempt":1})");
  CHECK(attempts->load() == 1);
}

TEST_CASE("long-activity's runtime refuses a heartbeat interval that isn't shorter than the lease", "[example][long_activity]") {
  // A lease is only ever lost when the process holding it stops (see chunked-checkpoint): the engine won't
  // be configured to renew a lease less often than it lasts.
  auto attempts = std::make_shared<std::atomic<int>>(0);
  auto executor = centurion::engine::async::thread_executor{};
  auto host     = example::open_runtime({.lease_ = std::chrono::milliseconds{300}, .heartbeat_ = std::chrono::milliseconds{300}},
                                        executor, attempts);
  CHECK_FALSE(host.has_value());
}
