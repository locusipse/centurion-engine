// Verifies `centurion.engine.extension`'s descriptor registration, authorization, and adapted dispatch.
// Exercises the acceptance scenarios cited by task 6465 (test_scenario 2652-2655): an external
// implementation executing through normal durable dispatch, an empty catalog and nullable-result
// handling, duplicate/incompatible registration and unauthorized/widened/downgraded invocation refusal,
// and bounded concurrent per-attempt handler instantiation with drain-before-destruction.
#include <catch2/catch_test_macros.hpp>

import centurion.engine.activity;
import centurion.engine.async;
import centurion.engine.extension;
import centurion.engine.store;
import std;

namespace {

using centurion::engine::store::timestamp;

auto test_time(std::int64_t offset_ms = 0) -> timestamp {
  return timestamp(std::chrono::milliseconds(1'770'000'000'000 + offset_ms));
}

auto make_claim(std::string activity_type, centurion::engine::store::activity_effect effect, std::string input_json)
    -> centurion::engine::store::activity_claim {
  centurion::engine::store::activity activity{
      .id_                         = "019b0000-0000-7000-8000-000000000001",
      .run_id_                     = "019b0000-0000-7000-8000-000000000002",
      .command_key_                = "extension-test",
      .activity_type_              = std::move(activity_type),
      .effect_                     = effect,
      .idempotency_key_            = std::nullopt,
      .reconciliation_policy_json_ = "{}",
      .late_result_policy_json_    = "{}",
      .status_                     = centurion::engine::store::activity_status::running,
      .input_json_                 = std::move(input_json),
      .input_sha256_               = "0",
      .result_json_                = std::nullopt,
      .error_json_                 = std::nullopt,
      .retry_policy_json_          = "{}",
      .timeout_at_                 = std::nullopt,
      .next_attempt_at_            = std::nullopt,
      .lease_owner_                = "worker-1",
      .lease_expires_at_           = test_time(60'000),
      .heartbeat_at_               = std::nullopt,
      .lease_generation_           = 1,
      .cancellation_generation_    = 1,
      .attempt_count_              = 1,
      .created_at_                 = test_time(),
      .started_at_                 = test_time(),
      .completed_at_               = std::nullopt,
      .contract_id_                = std::nullopt,
  };
  centurion::engine::store::activity_attempt attempt{
      .id_               = "019b0000-0000-7000-8000-000000000003",
      .activity_id_      = activity.id_,
      .ordinal_          = 1,
      .worker_id_        = "worker-1",
      .lease_generation_ = 1,
      .dispatch_         = centurion::engine::store::dispatch_state::dispatched,
      .status_           = centurion::engine::store::attempt_status::running,
      .error_class_      = std::nullopt,
      .error_message_    = std::nullopt,
      .retry_after_at_   = std::nullopt,
      .started_at_       = test_time(),
      .heartbeat_at_     = std::nullopt,
      .completed_at_     = std::nullopt,
  };
  return centurion::engine::store::activity_claim{
      .activity_ = std::move(activity), .attempt_ = std::move(attempt), .reservation_ = std::nullopt};
}

auto make_context(std::string activity_type, centurion::engine::store::activity_effect effect, std::string input_json = "{}")
    -> centurion::engine::activity::activity_context {
  return centurion::engine::activity::activity_context{
      .claim_        = make_claim(std::move(activity_type), effect, std::move(input_json)),
      .cancellation_ = std::stop_token(),
  };
}

/** @brief Minimal descriptor factory shared by every test. */
auto make_descriptor(std::vector<std::string> capabilities = {}, bool nullable = false, std::size_t concurrency = 1)
    -> centurion::engine::extension::activity_descriptor {
  return centurion::engine::extension::activity_descriptor{
      .namespace_               = "fixtures",
      .name_                    = "echo",
      .contract_version_        = 1,
      .input_schema_digest_     = "sha256:input",
      .result_schema_digest_    = "sha256:result",
      .result_nullable_         = nullable,
      .effect_                  = centurion::engine::store::activity_effect::idempotent,
      .required_capabilities_   = std::move(capabilities),
      .max_concurrent_attempts_ = concurrency,
  };
}

/**
 * @brief Sleep, then flag completion; spawned as an owned child to outlive its handler's `execute` return.
 *
 * A free coroutine, not a capturing lambda: an immediately-invoked lambda coroutine's closure temporary is
 * destroyed at the end of its full expression, long before a scope-spawned coroutine actually resumes.
 */
auto mark_finished_after(std::shared_ptr<std::atomic_bool> finished, std::chrono::milliseconds delay)
    -> centurion::engine::async::task<void> {
  co_await centurion::engine::async::sleep_for(delay);
  finished->store(true, std::memory_order_release);
}

/** @brief Handler that immediately returns a fixed successful or null outcome. */
class immediate_handler final : public centurion::engine::extension::activity_handler {
  std::optional<std::string> _result_json;

public:
  explicit immediate_handler(std::optional<std::string> result_json) : _result_json(std::move(result_json)) {
  }

  auto execute(centurion::engine::async::task_scope&, centurion::engine::activity::activity_context)
      -> centurion::engine::async::task<centurion::engine::activity::execution_result> override {
    co_return centurion::engine::activity::execution_result{
        .status_        = centurion::engine::activity::execution_status::succeeded,
        .result_json_   = _result_json,
        .error_class_   = {},
        .error_message_ = {},
        .error_json_    = std::nullopt,
        .retry_after_   = std::nullopt,
    };
  }
};

/** @brief Handler counting live instances and proving drain runs before destruction. */
class lingering_handler final : public centurion::engine::extension::activity_handler {
  std::shared_ptr<std::atomic_size_t> _alive;
  std::shared_ptr<std::atomic_bool>   _owned_work_finished;
  std::shared_ptr<std::atomic_bool>   _destroyed_before_drain;
  std::chrono::milliseconds           _owned_work_delay;

public:
  lingering_handler(std::shared_ptr<std::atomic_size_t> alive, std::shared_ptr<std::atomic_bool> owned_work_finished,
                    std::shared_ptr<std::atomic_bool> destroyed_before_drain, std::chrono::milliseconds owned_work_delay)
      : _alive(std::move(alive)), _owned_work_finished(std::move(owned_work_finished)),
        _destroyed_before_drain(std::move(destroyed_before_drain)), _owned_work_delay(owned_work_delay) {
    _alive->fetch_add(1, std::memory_order_acq_rel);
  }

  ~lingering_handler() override {
    if (!_owned_work_finished->load(std::memory_order_acquire)) {
      _destroyed_before_drain->store(true, std::memory_order_release);
    }
    _alive->fetch_sub(1, std::memory_order_acq_rel);
  }

  auto execute(centurion::engine::async::task_scope& owned_work, centurion::engine::activity::activity_context)
      -> centurion::engine::async::task<centurion::engine::activity::execution_result> override {
    REQUIRE(owned_work.spawn(mark_finished_after(_owned_work_finished, _owned_work_delay)));
    co_return centurion::engine::activity::execution_result{
        .status_        = centurion::engine::activity::execution_status::succeeded,
        .result_json_   = R"json({"ok":true})json",
        .error_class_   = {},
        .error_message_ = {},
        .error_json_    = std::nullopt,
        .retry_after_   = std::nullopt,
    };
  }
};

/** @brief Handler that blocks in owned work until explicitly released, to hold a concurrency slot open. */
class held_handler final : public centurion::engine::extension::activity_handler {
  std::chrono::milliseconds _hold;

public:
  explicit held_handler(std::chrono::milliseconds hold) : _hold(hold) {
  }

  auto execute(centurion::engine::async::task_scope&, centurion::engine::activity::activity_context)
      -> centurion::engine::async::task<centurion::engine::activity::execution_result> override {
    co_await centurion::engine::async::sleep_for(_hold);
    co_return centurion::engine::activity::execution_result{
        .status_        = centurion::engine::activity::execution_status::succeeded,
        .result_json_   = R"json({"ok":true})json",
        .error_class_   = {},
        .error_message_ = {},
        .error_json_    = std::nullopt,
        .retry_after_   = std::nullopt,
    };
  }
};

/**
 * @brief Await one adapted handler invocation and capture its outcome.
 *
 * A free coroutine, not a capturing lambda: a lambda coroutine's captures live in its closure object, and an
 * immediately-invoked closure temporary is destroyed at the end of its full expression, long before a
 * scope-spawned coroutine actually resumes on its executor. A free coroutine's parameters are copied into
 * its own frame, so the references below stay valid for its entire lifetime.
 */
auto invoke_handler(const centurion::engine::activity::activity_registration&     registration,
                    centurion::engine::activity::activity_context                 context,
                    std::optional<centurion::engine::activity::execution_result>& outcome)
    -> centurion::engine::async::task<void> {
  outcome = co_await registration.handler_(std::move(context));
}

/** @brief Run one adapted handler to completion on a dedicated dispatch scope and return its outcome. */
auto run_once(const centurion::engine::activity::activity_registration& registration,
              centurion::engine::async::executor& dispatch_executor, centurion::engine::activity::activity_context context)
    -> centurion::engine::activity::execution_result {
  centurion::engine::async::task_scope                         scope(dispatch_executor);
  std::optional<centurion::engine::activity::execution_result> outcome;
  REQUIRE(scope.spawn(invoke_handler(registration, std::move(context), outcome)));
  auto joined = scope.join();
  REQUIRE(joined.failures_.empty());
  REQUIRE(outcome.has_value());
  return std::move(*outcome);
}

auto wait_until(const std::function<bool()>& predicate, std::chrono::milliseconds timeout) -> bool {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    if (predicate()) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  return predicate();
}

} // namespace

TEST_CASE("extension registry adapts an authorized factory through normal durable dispatch",
          "[extension][registry][happy-path][scenario-2652]") {
  centurion::engine::extension::registry    registry;
  centurion::engine::async::thread_executor extension_executor;
  auto                                      descriptor = make_descriptor({"cap.a"});

  REQUIRE(
      registry
          .register_extension(
              descriptor, [] { return std::make_unique<immediate_handler>(R"json({"echoed":true})json"); }, extension_executor)
          .has_value());
  REQUIRE(registry.authorize(descriptor.qualified_name(), {"cap.a"}).has_value());
  REQUIRE(registry.is_authorized(descriptor.qualified_name()));

  auto adapted = registry.adapt(descriptor.qualified_name());
  REQUIRE(adapted.has_value());
  CHECK(adapted->activity_type_ == descriptor.qualified_name());
  CHECK(adapted->effect_ == centurion::engine::store::activity_effect::idempotent);

  centurion::engine::async::thread_executor dispatch_executor;
  auto result = run_once(*adapted, dispatch_executor,
                         make_context(descriptor.qualified_name(), centurion::engine::store::activity_effect::idempotent,
                                      R"json({"requested_capabilities":["cap.a"]})json"));
  CHECK(result.status_ == centurion::engine::activity::execution_status::succeeded);
  REQUIRE(result.result_json_.has_value());
  CHECK(*result.result_json_ == R"json({"echoed":true})json");
}

TEST_CASE("extension registry treats an empty catalog as valid and enforces nullable-result schema",
          "[extension][registry][empty-null][scenario-2653]") {
  centurion::engine::extension::registry registry;
  CHECK(registry.size() == 0);
  auto missing = registry.adapt("fixtures.absent@1");
  REQUIRE_FALSE(missing.has_value());
  CHECK(missing.error().code() == centurion::engine::extension::error_code::unknown_extension);

  centurion::engine::async::thread_executor extension_executor;
  centurion::engine::async::thread_executor dispatch_executor;

  SECTION("a nullable contract accepts and replays a null result exactly") {
    auto nullable_descriptor = make_descriptor({}, /*nullable=*/true);
    REQUIRE(
        registry
            .register_extension(
                nullable_descriptor, [] { return std::make_unique<immediate_handler>(std::string("null")); }, extension_executor)
            .has_value());
    REQUIRE(registry.authorize(nullable_descriptor.qualified_name(), {}).has_value());
    auto adapted = registry.adapt(nullable_descriptor.qualified_name());
    REQUIRE(adapted.has_value());
    auto result =
        run_once(*adapted, dispatch_executor,
                 make_context(nullable_descriptor.qualified_name(), centurion::engine::store::activity_effect::idempotent));
    CHECK(result.status_ == centurion::engine::activity::execution_status::succeeded);
    REQUIRE(result.result_json_.has_value());
    CHECK(*result.result_json_ == "null");
  }

  SECTION("a non-nullable contract classifies a null result as a failure") {
    auto strict_descriptor = make_descriptor({}, /*nullable=*/false);
    REQUIRE(
        registry
            .register_extension(
                strict_descriptor, [] { return std::make_unique<immediate_handler>(std::string("null")); }, extension_executor)
            .has_value());
    REQUIRE(registry.authorize(strict_descriptor.qualified_name(), {}).has_value());
    auto adapted = registry.adapt(strict_descriptor.qualified_name());
    REQUIRE(adapted.has_value());
    auto result =
        run_once(*adapted, dispatch_executor,
                 make_context(strict_descriptor.qualified_name(), centurion::engine::store::activity_effect::idempotent));
    CHECK(result.status_ == centurion::engine::activity::execution_status::failed);
    CHECK(result.error_class_ == "invalid_result");
  }
}

TEST_CASE("extension registry refuses duplicate registration, unauthorized invocation, downgrade, and widened grants",
          "[extension][registry][error][scenario-2654]") {
  centurion::engine::extension::registry    registry;
  centurion::engine::async::thread_executor extension_executor;
  auto                                      descriptor  = make_descriptor({"cap.a"});
  auto                                      invocations = std::make_shared<std::atomic_size_t>(0);
  auto                                      factory     = [invocations] {
    invocations->fetch_add(1, std::memory_order_acq_rel);
    return std::make_unique<immediate_handler>(R"json({"ok":true})json");
  };

  REQUIRE(registry.register_extension(descriptor, factory, extension_executor).has_value());

  SECTION("registering the identical descriptor again fails before any effect") {
    auto again = registry.register_extension(descriptor, factory, extension_executor);
    REQUIRE_FALSE(again.has_value());
    CHECK(again.error().code() == centurion::engine::extension::error_code::duplicate_descriptor);
    CHECK(registry.size() == 1);
  }

  SECTION("registering an inconsistent descriptor under the same qualified name fails before any effect") {
    auto inconsistent             = descriptor;
    inconsistent.result_nullable_ = true;
    auto again                    = registry.register_extension(inconsistent, factory, extension_executor);
    REQUIRE_FALSE(again.has_value());
    CHECK(again.error().code() == centurion::engine::extension::error_code::incompatible_descriptor);
    CHECK(registry.size() == 1);
  }

  SECTION("authorization must grant exactly the required capabilities") {
    auto missing_required = registry.authorize(descriptor.qualified_name(), {});
    REQUIRE_FALSE(missing_required.has_value());
    CHECK(missing_required.error().code() == centurion::engine::extension::error_code::invalid_authorization);

    auto widened = registry.authorize(descriptor.qualified_name(), {"cap.a", "cap.extra"});
    REQUIRE_FALSE(widened.has_value());
    CHECK(widened.error().code() == centurion::engine::extension::error_code::invalid_authorization);
    CHECK_FALSE(registry.is_authorized(descriptor.qualified_name()));
  }

  centurion::engine::async::thread_executor dispatch_executor;

  SECTION("a registered but unauthorized activity is refused before its factory ever runs") {
    auto adapted = registry.adapt(descriptor.qualified_name());
    REQUIRE(adapted.has_value());
    auto result = run_once(*adapted, dispatch_executor,
                           make_context(descriptor.qualified_name(), centurion::engine::store::activity_effect::idempotent));
    CHECK(result.status_ == centurion::engine::activity::execution_status::failed);
    CHECK(result.error_class_ == "unauthorized");
    CHECK(invocations->load() == 0);
  }

  REQUIRE(registry.authorize(descriptor.qualified_name(), {"cap.a"}).has_value());
  auto adapted = registry.adapt(descriptor.qualified_name());
  REQUIRE(adapted.has_value());

  SECTION("caller input cannot downgrade the frozen effect class") {
    auto result = run_once(*adapted, dispatch_executor,
                           make_context(descriptor.qualified_name(), centurion::engine::store::activity_effect::pure,
                                        R"json({"requested_capabilities":["cap.a"]})json"));
    CHECK(result.status_ == centurion::engine::activity::execution_status::failed);
    CHECK(result.error_class_ == "effect_mismatch");
    CHECK(invocations->load() == 0);
  }

  SECTION("caller input cannot widen its authorized capability grant") {
    auto result = run_once(*adapted, dispatch_executor,
                           make_context(descriptor.qualified_name(), centurion::engine::store::activity_effect::idempotent,
                                        R"json({"requested_capabilities":["cap.a","cap.extra"]})json"));
    CHECK(result.status_ == centurion::engine::activity::execution_status::failed);
    CHECK(result.error_class_ == "capability_mismatch");
    CHECK(invocations->load() == 0);
  }
}

TEST_CASE("extension registry bounds concurrent handler instances and refuses beyond the ceiling",
          "[extension][registry][edge][scenario-2655]") {
  centurion::engine::extension::registry    registry;
  centurion::engine::async::thread_executor extension_executor;
  auto                                      descriptor = make_descriptor({}, false, /*concurrency=*/2);
  auto                                      created    = std::make_shared<std::atomic_size_t>(0);

  REQUIRE(registry
              .register_extension(
                  descriptor,
                  [created] {
                    created->fetch_add(1, std::memory_order_acq_rel);
                    return std::make_unique<held_handler>(std::chrono::milliseconds(200));
                  },
                  extension_executor)
              .has_value());
  REQUIRE(registry.authorize(descriptor.qualified_name(), {}).has_value());
  auto adapted = registry.adapt(descriptor.qualified_name());
  REQUIRE(adapted.has_value());

  centurion::engine::async::thread_executor                                   dispatch_executor;
  centurion::engine::async::task_scope                                        scope(dispatch_executor);
  std::array<std::optional<centurion::engine::activity::execution_result>, 2> first_two;

  for (auto index = 0; index < 2; ++index) {
    REQUIRE(scope.spawn(
        invoke_handler(*adapted, make_context(descriptor.qualified_name(), centurion::engine::store::activity_effect::idempotent),
                       first_two[static_cast<std::size_t>(index)])));
  }

  REQUIRE(
      wait_until([&] { return registry.active_instances(descriptor.qualified_name()) == 2; }, std::chrono::milliseconds(500)));

  // A third concurrent attempt is refused while both slots are held.
  auto third = run_once(*adapted, dispatch_executor,
                        make_context(descriptor.qualified_name(), centurion::engine::store::activity_effect::idempotent));
  CHECK(third.status_ == centurion::engine::activity::execution_status::failed);
  CHECK(third.error_class_ == "capacity_exhausted");

  auto joined = scope.join();
  CHECK(joined.failures_.empty());
  REQUIRE(first_two[0].has_value());
  REQUIRE(first_two[1].has_value());
  CHECK(first_two[0]->status_ == centurion::engine::activity::execution_status::succeeded);
  CHECK(first_two[1]->status_ == centurion::engine::activity::execution_status::succeeded);
  CHECK(created->load() == 2);
  CHECK(registry.active_instances(descriptor.qualified_name()) == 0);
}

TEST_CASE("extension registry drains owned work before a handler instance is destroyed",
          "[extension][registry][edge][scenario-2655]") {
  centurion::engine::extension::registry    registry;
  centurion::engine::async::thread_executor extension_executor;
  auto                                      descriptor             = make_descriptor({}, false, 1);
  auto                                      alive                  = std::make_shared<std::atomic_size_t>(0);
  auto                                      owned_work_finished    = std::make_shared<std::atomic_bool>(false);
  auto                                      destroyed_before_drain = std::make_shared<std::atomic_bool>(false);

  REQUIRE(registry
              .register_extension(
                  descriptor,
                  [alive, owned_work_finished, destroyed_before_drain] {
                    return std::make_unique<lingering_handler>(alive, owned_work_finished, destroyed_before_drain,
                                                               std::chrono::milliseconds(150));
                  },
                  extension_executor)
              .has_value());
  REQUIRE(registry.authorize(descriptor.qualified_name(), {}).has_value());
  auto adapted = registry.adapt(descriptor.qualified_name());
  REQUIRE(adapted.has_value());

  centurion::engine::async::thread_executor dispatch_executor;
  auto result = run_once(*adapted, dispatch_executor,
                         make_context(descriptor.qualified_name(), centurion::engine::store::activity_effect::idempotent));
  CHECK(result.status_ == centurion::engine::activity::execution_status::succeeded);
  CHECK(owned_work_finished->load(std::memory_order_acquire));
  CHECK_FALSE(destroyed_before_drain->load(std::memory_order_acquire));
  CHECK(alive->load(std::memory_order_acquire) == 0);
}

TEST_CASE("an adapted registration carries the capacity given at registration (ADR-0028)", "[extension][registry][capacity]") {
  centurion::engine::extension::registry    registry;
  centurion::engine::async::thread_executor extension_executor;
  auto const                                descriptor = make_descriptor();
  auto                                      capacity   = std::make_shared<std::atomic_size_t>(0);
  REQUIRE(registry
              .register_extension(
                  descriptor, [] { return std::make_unique<immediate_handler>(R"json({"ok":true})json"); }, extension_executor,
                  [capacity] { return capacity->load(); })
              .has_value());
  auto adapted = registry.adapt(descriptor.qualified_name());
  REQUIRE(adapted.has_value());
  REQUIRE(adapted->capacity_);
  CHECK(adapted->capacity_() == 0U);
  capacity->store(4);
  CHECK(adapted->capacity_() == 4U);
}

TEST_CASE("an adapted handler waits for its owned work without spinning a thread", "[extension][registry][wait]") {
  centurion::engine::extension::registry    registry;
  centurion::engine::async::thread_executor extension_executor;
  auto const                                descriptor = make_descriptor();
  REQUIRE(registry
              .register_extension(
                  descriptor, [] { return std::make_unique<held_handler>(std::chrono::milliseconds(400)); }, extension_executor)
              .has_value());
  REQUIRE(registry.authorize(descriptor.qualified_name(), {}).has_value());
  auto adapted = registry.adapt(descriptor.qualified_name());
  REQUIRE(adapted.has_value());

  centurion::engine::async::thread_executor dispatch_executor;
  auto const                                cpu_before = std::clock();
  auto       result = run_once(*adapted, dispatch_executor,
                               make_context(descriptor.qualified_name(), centurion::engine::store::activity_effect::idempotent));
  auto const cpu_used = std::chrono::duration<double>(static_cast<double>(std::clock() - cpu_before) / CLOCKS_PER_SEC);
  CHECK(result.status_ == centurion::engine::activity::execution_status::succeeded);
  // A 400 ms handler: waiting by polling would burn most of that on one core.
  CHECK(cpu_used < std::chrono::milliseconds(150));
}
