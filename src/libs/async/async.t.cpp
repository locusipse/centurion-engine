// Verifies the engine's structured coroutine and executor primitives.
// The suite covers scheduling, timers, cancellation, task/stream completion, executor affinity, and destruction while
// suspended for `centurion.engine.async`.
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers.hpp>

import centurion.engine.async;
import std;

namespace {

auto deferred_value() -> centurion::engine::async::task<int> {
  co_await centurion::engine::async::reschedule();
  co_return 42;
}

auto consume_value(int& result) -> centurion::engine::async::task<void> {
  result = co_await deferred_value();
}

auto observe_cancellation(bool& observed, int& live_locals) -> centurion::engine::async::task<void> {
  struct lifetime {
    int* count_;

    explicit lifetime(int& count) : count_(std::addressof(count)) {
      ++*count_;
    }

    ~lifetime() {
      --*count_;
    }
  } local(live_locals);

  co_await centurion::engine::async::reschedule();
  const auto token = co_await centurion::engine::async::current_stop_token();
  observed         = token.stop_requested();
}

auto fail_child() -> centurion::engine::async::task<int> {
  co_await centurion::engine::async::reschedule();
  throw std::runtime_error("child failed");
}

auto propagate_failure() -> centurion::engine::async::task<void> {
  static_cast<void>(co_await fail_child());
}

auto retain_parameter(std::shared_ptr<int> retained) -> centurion::engine::async::task<void> {
  static_cast<void>(retained);
  co_return;
}

auto wait_for_timer(std::optional<centurion::engine::async::wait_status>& result) -> centurion::engine::async::task<void> {
  result = co_await centurion::engine::async::sleep_for(std::chrono::milliseconds(10));
}

auto wait_until_timer(std::chrono::steady_clock::time_point                 deadline,
                      std::optional<centurion::engine::async::wait_status>& result) -> centurion::engine::async::task<void> {
  result = co_await centurion::engine::async::sleep_until(deadline);
}

auto record_threaded_timer(std::array<std::thread::id, 2>& threads, centurion::engine::async::wait_status& status)
    -> centurion::engine::async::task<void> {
  threads[0] = std::this_thread::get_id();
  status     = co_await centurion::engine::async::sleep_for(std::chrono::milliseconds(5));
  threads[1] = std::this_thread::get_id();
}

auto wait_for_cancellation(centurion::engine::async::wait_status& status) -> centurion::engine::async::task<void> {
  status = co_await centurion::engine::async::sleep_for(std::chrono::hours(1));
}

} // namespace

TEST_CASE("typed tasks and continuations are always deferred", "[async][task][executor]") {
  centurion::engine::async::manual_executor executor;
  centurion::engine::async::task_scope      scope(executor);
  int                                       result = 0;

  REQUIRE(scope.spawn(consume_value(result)));
  CHECK(result == 0);
  CHECK(executor.pending() == 1U);

  REQUIRE(executor.run_one());
  CHECK(result == 0);
  CHECK(executor.pending() == 1U);

  auto joined = scope.join();
  CHECK(result == 42);
  CHECK(joined.completed_ == 1U);
  CHECK(joined.failures_.empty());
  CHECK(executor.pending() == 0U);
}

TEST_CASE("resume_on continues on another executor until the task reschedules home", "[async][task][executor]") {
  centurion::engine::async::manual_executor home;
  centurion::engine::async::manual_executor away;
  centurion::engine::async::task_scope      scope(home);
  std::vector<std::string>                  steps;

  auto body = [&]() -> centurion::engine::async::task<void> {
    steps.emplace_back("home");
    co_await centurion::engine::async::resume_on(away);
    steps.emplace_back("away");
    co_await centurion::engine::async::reschedule();
    steps.emplace_back("back");
  };
  REQUIRE(scope.spawn(body()));
  REQUIRE(home.run_one());
  CHECK(steps == std::vector<std::string>{"home"});
  CHECK(home.pending() == 0U);
  CHECK(away.pending() == 1U);

  REQUIRE(away.run_one());
  CHECK(steps == std::vector<std::string>{"home", "away"});
  CHECK(away.pending() == 0U);
  CHECK(home.pending() == 1U);

  REQUIRE(home.run_one());
  CHECK(steps == std::vector<std::string>{"home", "away", "back"});
  CHECK(scope.join().failures_.empty());
}

TEST_CASE("a scope joined from another thread may be destroyed as soon as join returns", "[async][scope][thread]") {
  // The joiner destroys the scope the moment its last child is counted, while the executor's thread may still be
  // completing that child. Nothing of the scope may be touched after the count drops.
  centurion::engine::async::thread_executor executor;
  for (auto round = 0; round < 2000; ++round) {
    auto done  = std::make_unique<centurion::engine::async::task_scope>(executor);
    auto value = 0;
    auto body  = [](int& out) -> centurion::engine::async::task<void> {
      out = 1;
      co_return;
    };
    REQUIRE(done->spawn(body(value)));
    CHECK(done->join().failures_.empty());
    done.reset();
    CHECK(value == 1);
  }
}

TEST_CASE("scope cancellation reaches children and destruction drains suspended frames", "[async][scope][cancellation]") {
  centurion::engine::async::manual_executor executor;
  bool                                      observed    = false;
  int                                       live_locals = 0;

  {
    centurion::engine::async::task_scope scope(executor);
    REQUIRE(scope.spawn(observe_cancellation(observed, live_locals)));
    CHECK(scope.active() == 1U);
    REQUIRE(scope.request_stop());
  }

  CHECK(observed);
  CHECK(live_locals == 0);
  CHECK(executor.pending() == 0U);
}

TEST_CASE("a scope reports each completed child after counting it", "[async][scope][observer]") {
  centurion::engine::async::manual_executor           executor;
  std::vector<std::size_t>                            active_when_reported;
  std::optional<centurion::engine::async::task_scope> scope;
  scope.emplace(executor, [&] { active_when_reported.push_back(scope->active()); });

  REQUIRE(scope->spawn(propagate_failure()));
  REQUIRE(scope->spawn(propagate_failure()));
  executor.run_until_idle();

  // Both completions are reported, each after the scope stopped counting that child, failures included.
  CHECK(active_when_reported == std::vector<std::size_t>{1U, 0U});
  CHECK(scope->join().failures_.size() == 2U);
}

TEST_CASE("child exceptions are observed by the owning scope", "[async][task][error]") {
  centurion::engine::async::manual_executor executor;
  centurion::engine::async::task_scope      scope(executor);

  REQUIRE(scope.spawn(propagate_failure()));
  auto joined = scope.join();
  REQUIRE(joined.failures_.size() == 1U);
  CHECK_THROWS_WITH(std::rethrow_exception(joined.failures_.front()), "child failed");
}

TEST_CASE("destroying an unstarted task releases its coroutine frame", "[async][task][lifetime]") {
  auto retained = std::make_shared<int>(42);
  auto weak     = std::weak_ptr<int>(retained);
  {
    auto unstarted = retain_parameter(retained);
    retained.reset();
    CHECK_FALSE(weak.expired());
  }
  CHECK(weak.expired());
}

TEST_CASE("manual time releases a timer only after its deadline", "[async][timer][deadline]") {
  centurion::engine::async::manual_executor            executor;
  centurion::engine::async::task_scope                 scope(executor);
  std::optional<centurion::engine::async::wait_status> result;

  REQUIRE(scope.spawn(wait_for_timer(result)));
  REQUIRE(executor.run_one());
  CHECK_FALSE(result.has_value());
  CHECK(executor.pending() == 1U);
  CHECK(executor.advance_by(std::chrono::milliseconds(9)) == 0U);
  CHECK_FALSE(result.has_value());
  CHECK(executor.advance_by(std::chrono::milliseconds(1)) > 0U);
  REQUIRE(result.has_value());
  CHECK(*result == centurion::engine::async::wait_status::elapsed);
  CHECK(scope.join().completed_ == 1U);
  CHECK(executor.pending() == 0U);
}

TEST_CASE("timer cancellation wins once and suppresses future deadline work", "[async][timer][cancellation]") {
  centurion::engine::async::manual_executor            executor;
  centurion::engine::async::task_scope                 scope(executor);
  std::optional<centurion::engine::async::wait_status> result;

  REQUIRE(scope.spawn(wait_for_timer(result)));
  REQUIRE(executor.run_one());
  REQUIRE(scope.request_stop());
  CHECK_FALSE(result.has_value());
  REQUIRE(executor.run_until_idle() > 0U);
  REQUIRE(result.has_value());
  CHECK(*result == centurion::engine::async::wait_status::cancelled);
  auto joined = scope.join();
  CHECK(joined.completed_ == 1U);
  CHECK(joined.failures_.empty());
  CHECK(executor.pending() == 0U);
  CHECK(executor.advance_by(std::chrono::hours(1)) == 0U);
  CHECK(joined.completed_ == 1U);
}

TEST_CASE("an already due timer still resumes through queued executor turns", "[async][timer][executor]") {
  centurion::engine::async::manual_executor            executor;
  centurion::engine::async::task_scope                 scope(executor);
  std::optional<centurion::engine::async::wait_status> result;

  REQUIRE(scope.spawn(wait_until_timer(executor.now(), result)));
  REQUIRE(executor.run_one());
  CHECK_FALSE(result.has_value());
  REQUIRE(executor.run_one());
  CHECK_FALSE(result.has_value());
  REQUIRE(executor.run_one());
  REQUIRE(result.has_value());
  CHECK(*result == centurion::engine::async::wait_status::elapsed);
  CHECK(scope.join().completed_ == 1U);
}

TEST_CASE("scope destruction cancels and drains a sleeping child", "[async][timer][scope][lifetime]") {
  centurion::engine::async::manual_executor            executor;
  std::optional<centurion::engine::async::wait_status> result;

  {
    centurion::engine::async::task_scope scope(executor);
    REQUIRE(scope.spawn(wait_for_timer(result)));
    REQUIRE(executor.run_one());
    CHECK_FALSE(result.has_value());
    CHECK(executor.pending() == 1U);
  }

  REQUIRE(result.has_value());
  CHECK(*result == centurion::engine::async::wait_status::cancelled);
  CHECK(executor.pending() == 0U);
}

TEST_CASE("thread executor keeps callbacks serialized on one event-loop thread", "[async][executor][thread]") {
  centurion::engine::async::thread_executor executor;
  constexpr auto                            work_count = 16;
  std::latch                                completed(work_count);
  std::atomic_int                           active{};
  std::atomic_int                           maximum{};
  std::mutex                                threads_mutex;
  std::vector<std::thread::id>              threads;

  for (auto index = 0; index < work_count; ++index) {
    executor.post([&] {
      const auto current = active.fetch_add(1, std::memory_order_acq_rel) + 1;
      maximum.store(std::max(maximum.load(std::memory_order_acquire), current), std::memory_order_release);
      {
        std::scoped_lock lock(threads_mutex);
        threads.push_back(std::this_thread::get_id());
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
      active.fetch_sub(1, std::memory_order_acq_rel);
      completed.count_down();
    });
  }
  completed.wait();

  CHECK(maximum.load() == 1);
  REQUIRE(threads.size() == static_cast<std::size_t>(work_count));
  CHECK(std::ranges::all_of(threads, [&threads](std::thread::id thread) { return thread == threads.front(); }));
  CHECK(threads.front() != std::this_thread::get_id());
}

TEST_CASE("thread executor resumes timed tasks on its event-loop thread", "[async][executor][thread][timer]") {
  centurion::engine::async::thread_executor executor;
  centurion::engine::async::task_scope      scope(executor);
  std::array<std::thread::id, 2>            threads;
  auto                                      status = centurion::engine::async::wait_status::cancelled;

  REQUIRE(scope.spawn(record_threaded_timer(threads, status)));
  auto joined = scope.join();
  CHECK(joined.failures_.empty());
  CHECK(status == centurion::engine::async::wait_status::elapsed);
  CHECK(threads[0] == threads[1]);
  CHECK(threads[0] != std::this_thread::get_id());
}

TEST_CASE("thread executor wakes a cancelled long timer for scope drain", "[async][executor][thread][cancellation]") {
  centurion::engine::async::thread_executor executor;
  centurion::engine::async::task_scope      scope(executor);
  auto                                      status = centurion::engine::async::wait_status::elapsed;

  REQUIRE(scope.spawn(wait_for_cancellation(status)));
  REQUIRE(scope.request_stop());
  auto joined = scope.join();
  CHECK(joined.failures_.empty());
  CHECK(status == centurion::engine::async::wait_status::cancelled);
  CHECK(executor.pending() == 0U);
}

TEST_CASE("blocking executor bounds admission and drains accepted work", "[async][executor][blocking][saturation]") {
  std::latch entered(1);
  std::latch release(1);
  std::latch drained(1);
  {
    centurion::engine::async::blocking_executor executor(centurion::engine::async::blocking_executor_config{
        .worker_count_   = 1,
        .queue_capacity_ = 1,
    });
    REQUIRE(executor.try_post([&] {
      entered.count_down();
      release.wait();
    }) == centurion::engine::async::schedule_status::accepted);
    entered.wait();
    REQUIRE(executor.try_post([&] { drained.count_down(); }) == centurion::engine::async::schedule_status::accepted);
    CHECK(executor.try_post([] {}) == centurion::engine::async::schedule_status::saturated);
    CHECK(executor.pending() == 1U);
    release.count_down();
  }
  CHECK(drained.try_wait());
}

TEST_CASE("blocking executor preserves FIFO admission on a fixed worker", "[async][executor][blocking][fifo]") {
  std::latch                   entered(1);
  std::latch                   release(1);
  std::latch                   completed(3);
  std::mutex                   observations_mutex;
  std::vector<int>             order;
  std::vector<std::thread::id> threads;

  {
    centurion::engine::async::blocking_executor executor(centurion::engine::async::blocking_executor_config{
        .worker_count_   = 1,
        .queue_capacity_ = 3,
    });
    REQUIRE(executor.try_post([&] {
      entered.count_down();
      release.wait();
      std::scoped_lock lock(observations_mutex);
      order.push_back(1);
      threads.push_back(std::this_thread::get_id());
      completed.count_down();
    }) == centurion::engine::async::schedule_status::accepted);
    entered.wait();
    REQUIRE(executor.try_post([&] {
      std::scoped_lock lock(observations_mutex);
      order.push_back(2);
      threads.push_back(std::this_thread::get_id());
      completed.count_down();
    }) == centurion::engine::async::schedule_status::accepted);
    REQUIRE(executor.try_post([&] {
      std::scoped_lock lock(observations_mutex);
      order.push_back(3);
      threads.push_back(std::this_thread::get_id());
      completed.count_down();
    }) == centurion::engine::async::schedule_status::accepted);
    release.count_down();
  }

  REQUIRE(completed.try_wait());
  CHECK(order == std::vector{1, 2, 3});
  REQUIRE(threads.size() == 3U);
  CHECK(std::ranges::all_of(threads, [&threads](std::thread::id thread) { return thread == threads.front(); }));
}
