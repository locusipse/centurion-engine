// Verifies process-local run notification and subscription lifecycles.
// The suite exercises delivery, filtering, RAII removal, moves, concurrent publication, and teardown while preserving
// the invariant that the durable store—not notifications—is authoritative.
#include <catch2/catch_test_macros.hpp>

import centurion.engine.notify;
import std;

// ---------------------------------------------------------------------------
// Scenario 1497 — publish with no subscribers does not crash or hang.
// ---------------------------------------------------------------------------
TEST_CASE("publish with no subscribers does not crash or hang", "[notify][publish]") {
  centurion::engine::notify::run_notifier notifier;

  // Forward and repeated publishes should be silent no-ops.
  notifier.publish("run-aaa", 1U);
  notifier.publish("run-aaa", 2U);
  // Out-of-order hint: HWM stays at 2, no crash.
  notifier.publish("run-aaa", 1U);
  // Publish to a second run: no cross-run contamination.
  notifier.publish("run-bbb", 5U);
  // HWM for run-aaa must still be 2 (not regressed by run-bbb or the late 1).
  std::stop_source ss;
  auto             hwm = notifier.wait("run-aaa", 0U, ss.get_token());
  REQUIRE(hwm.has_value());
  CHECK(*hwm == 2U);
}

// ---------------------------------------------------------------------------
// Scenario 1498 — coalescing: wait() returns the high-water mark, not an
// intermediate sequence.
// ---------------------------------------------------------------------------
TEST_CASE("wait returns the coalesced high-water mark not an intermediate value", "[notify][wait][coalescing]") {
  centurion::engine::notify::run_notifier notifier;

  // Publish 50 hints before any waiter is registered.
  for (std::uint64_t i = 1U; i <= 50U; ++i) {
    notifier.publish("run-coal", i);
  }

  // A waiter asking "after sequence 0" observes 50 directly; no intermediate
  // values are delivered.
  std::stop_source ss;
  auto             hwm = notifier.wait("run-coal", 0U, ss.get_token());
  REQUIRE(hwm.has_value());
  CHECK(*hwm == 50U);

  // A waiter asking "after sequence 50" must block (the HWM is already 50).
  // Cancel it and verify the return is nullopt.
  std::stop_source cancel;
  auto             future = std::async(std::launch::async, [&] {
    return notifier.wait("run-coal", 50U, cancel.get_token());
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(30));
  cancel.request_stop();
  auto blocked = future.get();
  CHECK_FALSE(blocked.has_value());
}

// ---------------------------------------------------------------------------
// quiesce behaviour (supports scenario 1500 — hint during shutdown).
// ---------------------------------------------------------------------------
TEST_CASE("quiesce wakes blocked waiters and causes new waits to return cancelled", "[notify][quiesce]") {
  centurion::engine::notify::run_notifier notifier;
  std::stop_source                ss;

  // Start a background thread that will block on a hint that never arrives.
  auto future = std::async(std::launch::async, [&] {
    return notifier.wait("run-q", 0U, ss.get_token());
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(30));

  // Quiescing must unblock the waiter and return nullopt.
  notifier.quiesce();
  auto result = future.get();
  CHECK_FALSE(result.has_value());

  // New wait calls after quiesce must return nullopt immediately.
  auto immediate = notifier.wait("run-q", 0U, ss.get_token());
  CHECK_FALSE(immediate.has_value());

  // Publish after quiesce is a no-op and must not crash.
  notifier.publish("run-q", 1U);
  auto post_quiesce = notifier.wait("run-q", 0U, ss.get_token());
  CHECK_FALSE(post_quiesce.has_value());
}

// ---------------------------------------------------------------------------
// Scenario 1499 — unsubscribe racing with publish is sanitizer-clean and the
// callback never fires after registration destruction has completed.
// ---------------------------------------------------------------------------
TEST_CASE("unsubscribe concurrently with publish is sanitizer-clean", "[notify][unsubscribe][race]") {
  centurion::engine::notify::run_notifier notifier;

  // destruction_complete is set to true immediately after the registration
  // destructor returns.  If a callback invocation observes it as true, that
  // invocation happened after destruction — a use-after-free hazard.
  std::atomic<bool> destruction_complete{false};
  std::atomic<bool> callback_fired_after_destruction{false};

  auto reg = notifier.subscribe([&](std::string_view, std::uint64_t) {
    if (destruction_complete.load(std::memory_order_acquire)) {
      callback_fired_after_destruction.store(true, std::memory_order_release);
    }
  });

  // Background thread publishes 500 hints while the main thread destroys the
  // registration.  Both operations are mutex-protected inside run_notifier so
  // there must be no data race; TSan/ASan must report clean.
  std::atomic<bool> start_flag{false};
  auto              publisher = std::thread([&] {
    while (!start_flag.load(std::memory_order_acquire)) {
      std::this_thread::yield();
    }
    for (std::uint64_t i = 1U; i <= 500U; ++i) {
      notifier.publish("run-race", i);
    }
  });

  start_flag.store(true, std::memory_order_release);
  // Move-assign an empty registration, destructing the live one.  The
  // in-flight guard ensures this blocks until any concurrent callback
  // invocation finishes before remove_global() returns.
  reg = centurion::engine::notify::registration{};
  // No callback can fire for this subscription after this point.
  destruction_complete.store(true, std::memory_order_release);

  publisher.join();

  // Assert the invariant directly: no callback fired after destruction.
  CHECK_FALSE(callback_fired_after_destruction.load(std::memory_order_acquire));
}

// ---------------------------------------------------------------------------
// R2 — tracked_runs() stays zero when only a global subscriber is registered;
// exactly one run is tracked (and pruned) when subscribe_run() is active.
// ---------------------------------------------------------------------------
TEST_CASE("tracked_runs stays zero with only global subscribers", "[notify][hwm][bounded]") {
  centurion::engine::notify::run_notifier notifier;

  // Register a global subscriber only — no per-run subscriptions, no waiters.
  std::atomic<std::size_t> call_count{0};
  auto                     global_reg = notifier.subscribe([&](std::string_view, std::uint64_t) {
    call_count.fetch_add(1, std::memory_order_relaxed);
  });

  // Publish for many distinct runs.  Under the production-path fix, none of
  // these should insert an entry into the HWM table.
  for (std::uint64_t i = 1U; i <= 100U; ++i) {
    notifier.publish(std::format("run-bounded-{}", i), i);
  }

  // The global subscriber must have received every hint.
  CHECK(call_count.load(std::memory_order_acquire) == 100U);

  // No HWM entries must have been created: the table must remain empty.
  CHECK(notifier.tracked_runs() == 0U);

  // Quiescing must also leave the table empty (nothing to clear).
  notifier.quiesce();
  CHECK(notifier.tracked_runs() == 0U);
}

TEST_CASE("tracked_runs is exactly one while subscribe_run is active and pruned on unsubscribe",
          "[notify][hwm][bounded]") {
  centurion::engine::notify::run_notifier notifier;

  // No subscriptions initially — nothing tracked.
  CHECK(notifier.tracked_runs() == 0U);

  // A per-run subscription causes exactly that run to be tracked once a hint
  // arrives.
  {
    auto run_reg = notifier.subscribe_run("run-tracked", [](std::string_view, std::uint64_t) {});
    notifier.publish("run-tracked", 1U);
    CHECK(notifier.tracked_runs() == 1U);

    // A different run published with only global-style interest must not add
    // a second entry.
    notifier.publish("run-other", 99U);
    CHECK(notifier.tracked_runs() == 1U);

    // Destroying the per-run registration prunes the HWM entry.
  }
  CHECK(notifier.tracked_runs() == 0U);
}

// ---------------------------------------------------------------------------
// Global subscriber receives hints for all runs; per-run subscriber only sees
// its own run.
// ---------------------------------------------------------------------------
TEST_CASE("global subscribe receives all hints; subscribe_run filters by run", "[notify][subscribe]") {
  centurion::engine::notify::run_notifier notifier;

  std::vector<std::pair<std::string, std::uint64_t>> global_calls;
  std::vector<std::pair<std::string, std::uint64_t>> per_run_calls;

  auto global_reg = notifier.subscribe([&](std::string_view run_id, std::uint64_t seq) {
    global_calls.emplace_back(std::string(run_id), seq);
  });
  auto run_reg = notifier.subscribe_run("run-x", [&](std::string_view run_id, std::uint64_t seq) {
    per_run_calls.emplace_back(std::string(run_id), seq);
  });

  notifier.publish("run-x", 1U);
  notifier.publish("run-y", 2U);

  // Global subscriber sees both.
  REQUIRE(global_calls.size() == 2U);
  CHECK(global_calls[0].first == "run-x");
  CHECK(global_calls[0].second == 1U);
  CHECK(global_calls[1].first == "run-y");
  CHECK(global_calls[1].second == 2U);

  // Per-run subscriber sees only run-x.
  REQUIRE(per_run_calls.size() == 1U);
  CHECK(per_run_calls[0].first == "run-x");
  CHECK(per_run_calls[0].second == 1U);

  // After the per-run registration is released, further publishes to run-x
  // are no longer forwarded to it.
  run_reg = centurion::engine::notify::registration{};
  notifier.publish("run-x", 3U);
  CHECK(per_run_calls.size() == 1U); // unchanged
  CHECK(global_calls.size() == 3U);  // global still fires
}

// ---------------------------------------------------------------------------
// notify-publish-unwind-guard — a throwing subscriber callback must not
// strand a later subscription's in-flight count, nor prevent that later
// subscription from receiving the hint, nor propagate out of publish().
// ---------------------------------------------------------------------------
TEST_CASE("throwing subscriber callback does not strand later subscriptions' in-flight counts",
          "[notify][publish][exception]") {
  centurion::engine::notify::run_notifier notifier;

  std::atomic<int> later_global_calls{0};
  std::atomic<int> later_run_calls{0};

  // Registered first so it is collected and invoked before the two
  // subscribers below (globals are invoked before per-run subscribers, and
  // within each vector in registration order).  Prior to the fix, this
  // throw would unwind straight out of the invocation loop and skip the
  // in-flight decrement — and the invocation — for every subscriber after
  // it.
  auto throwing_reg = notifier.subscribe([](std::string_view, std::uint64_t) -> void {
    throw std::runtime_error("boom");
  });
  auto later_global_reg = notifier.subscribe([&](std::string_view, std::uint64_t) {
    later_global_calls.fetch_add(1, std::memory_order_relaxed);
  });
  auto later_run_reg = notifier.subscribe_run("run-throw", [&](std::string_view, std::uint64_t) {
    later_run_calls.fetch_add(1, std::memory_order_relaxed);
  });

  // The later global subscriber and the later per-run subscriber must both
  // still have been invoked despite the earlier throw.
  notifier.publish("run-throw", 1U);
  CHECK(later_global_calls.load(std::memory_order_relaxed) == 1);
  CHECK(later_run_calls.load(std::memory_order_relaxed) == 1);

  // wait() must observe the HWM the publish() call still recorded — the
  // throw did not corrupt notifier state.
  std::stop_source ss;
  auto             hwm = notifier.wait("run-throw", 0U, ss.get_token());
  REQUIRE(hwm.has_value());
  CHECK(*hwm == 1U);

  // Destroying every registration -- including the one whose callback threw
  // -- must return promptly.  If the throw had left its own or a later
  // subscription's in-flight count permanently incremented, the matching
  // registration destructor would block forever on callback_guard::cv_.
  auto destroy_all = std::async(std::launch::async, [&] {
    throwing_reg     = centurion::engine::notify::registration{};
    later_global_reg = centurion::engine::notify::registration{};
    later_run_reg    = centurion::engine::notify::registration{};
  });
  REQUIRE(destroy_all.wait_for(std::chrono::seconds(2)) == std::future_status::ready);

  // Subsequent publish/wait behaviour is unaffected: with no subscribers
  // left, HWM tracking becomes the sole delivery channel again.
  notifier.publish("run-throw", 2U);
  auto post = notifier.wait("run-throw", 1U, ss.get_token());
  REQUIRE(post.has_value());
  CHECK(*post == 2U);
}

// ---------------------------------------------------------------------------
// notify-publish-unwind-guard — multiple throwing subscribers occupying both
// the first and last positions of the same to_invoke sequence, stressed
// across many repeated publishes.  Every to_invoke entry gets its count_++
// while the notifier mutex is held (before the firing loop runs), so a
// single uncaught throw at an earlier position would leave every subsequent
// entry's already-incremented count permanently un-decremented.  Repeating
// the throw across many publishes checks that containment does not merely
// mask the bug once but prevents any accumulation across the run's whole
// lifetime, and mixes a global subscriber with a per-run subscriber for the
// same run so both dispatch paths are exercised.
// ---------------------------------------------------------------------------
TEST_CASE("multiple throwing subscribers at first and last positions do not strand survivors "
          "across repeated publishes",
          "[notify][publish][exception]") {
  centurion::engine::notify::run_notifier notifier;

  std::atomic<int> global_survivor_calls{0};
  std::atomic<int> run_survivor_calls{0};

  // to_invoke order is: all globals (registration order), then all per-run
  // subscribers for this run_id (registration order).  So throw_first is the
  // very first entry fired and throw_last is the very last.
  auto throw_first = notifier.subscribe([](std::string_view, std::uint64_t) -> void {
    throw std::runtime_error("first");
  });
  auto global_survivor = notifier.subscribe([&](std::string_view, std::uint64_t) {
    global_survivor_calls.fetch_add(1, std::memory_order_relaxed);
  });
  auto run_survivor = notifier.subscribe_run("run-multi-throw", [&](std::string_view, std::uint64_t) {
    run_survivor_calls.fetch_add(1, std::memory_order_relaxed);
  });
  auto throw_last = notifier.subscribe_run("run-multi-throw", [](std::string_view, std::uint64_t) -> void {
    throw std::logic_error("last");
  });

  constexpr int kPublishCount = 25;
  for (int i = 1; i <= kPublishCount; ++i) {
    // publish() must never let either throw escape to its own caller, on any
    // of the repeated calls.
    CHECK_NOTHROW(notifier.publish("run-multi-throw", static_cast<std::uint64_t>(i)));
  }

  // Both survivors must have been invoked on every one of the 25 publishes,
  // regardless of position relative to the two throwers.
  CHECK(global_survivor_calls.load(std::memory_order_relaxed) == kPublishCount);
  CHECK(run_survivor_calls.load(std::memory_order_relaxed) == kPublishCount);

  std::stop_source ss;
  auto             hwm = notifier.wait("run-multi-throw", 0U, ss.get_token());
  REQUIRE(hwm.has_value());
  CHECK(*hwm == static_cast<std::uint64_t>(kPublishCount));

  // Destroy all four registrations concurrently, including both throwing
  // ones.  If any of the 25 throwing publishes had left an in-flight count
  // permanently incremented for any of these four subscriptions, the
  // matching registration destructor would block forever on callback_guard's
  // condition variable.
  auto destroy_all = std::async(std::launch::async, [&] {
    throw_first     = centurion::engine::notify::registration{};
    global_survivor = centurion::engine::notify::registration{};
    run_survivor    = centurion::engine::notify::registration{};
    throw_last      = centurion::engine::notify::registration{};
  });
  REQUIRE(destroy_all.wait_for(std::chrono::seconds(2)) == std::future_status::ready);

  // Notifier remains fully functional after cleanup.
  notifier.publish("run-multi-throw", static_cast<std::uint64_t>(kPublishCount) + 1U);
  auto post = notifier.wait("run-multi-throw", static_cast<std::uint64_t>(kPublishCount), ss.get_token());
  REQUIRE(post.has_value());
  CHECK(*post == static_cast<std::uint64_t>(kPublishCount) + 1U);
}

// ---------------------------------------------------------------------------
// notify-publish-unwind-guard — exception containment must be a catch-all
// (`catch (...)`), not merely `catch (const std::exception&)`.  The
// production Doxygen contract explicitly promises containment of "both
// std::exception and non-standard throws"; a throw of a type that does not
// derive from std::exception (a bare int here) is a distinct, uncovered
// failure mode that the coder's two tests — which both throw
// std::exception-derived types — do not exercise.
// ---------------------------------------------------------------------------
TEST_CASE("publish contains a throw of a non-std::exception type", "[notify][publish][exception]") {
  centurion::engine::notify::run_notifier notifier;

  bool after_called = false;

  auto thrower = notifier.subscribe([](std::string_view, std::uint64_t) -> void {
    throw 42; // NOLINT — deliberately not std::exception-derived.
  });
  auto after = notifier.subscribe([&](std::string_view, std::uint64_t) { after_called = true; });

  CHECK_NOTHROW(notifier.publish("run-nonstd-throw", 1U));
  CHECK(after_called);
}

// ---------------------------------------------------------------------------
// notify-publish-unwind-guard — exception disposition: publish() contains
// (catches and discards) a throwing callback rather than propagating it, and
// keeps delivering the hint to every remaining subscriber.
// ---------------------------------------------------------------------------
TEST_CASE("publish contains a throwing subscriber callback and keeps delivering to the rest",
          "[notify][publish][exception]") {
  centurion::engine::notify::run_notifier notifier;

  std::vector<int> invoked_in_order;

  auto first  = notifier.subscribe([&](std::string_view, std::uint64_t) { invoked_in_order.push_back(1); });
  auto second = notifier.subscribe([&](std::string_view, std::uint64_t) -> void {
    invoked_in_order.push_back(2);
    throw std::logic_error("subscriber failure");
  });
  auto third = notifier.subscribe([&](std::string_view, std::uint64_t) { invoked_in_order.push_back(3); });

  // The exception disposition is observable here: publish() must not let the
  // second subscriber's exception escape to its own caller.
  CHECK_NOTHROW(notifier.publish("run-order", 1U));

  // All three subscribers ran, in registration order, despite the second one
  // throwing — delivery is not short-circuited by the contained exception.
  REQUIRE(invoked_in_order.size() == 3U);
  CHECK(invoked_in_order[0] == 1);
  CHECK(invoked_in_order[1] == 2);
  CHECK(invoked_in_order[2] == 3);
}
