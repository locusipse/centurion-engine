// Verifies pools of slots: the capacity, the queue's order, what gives a slot back, and the run deadline that a wait
// for a slot moves.
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <sqlite3.h>

import centurion.engine.crypto;
import centurion.engine.store;
import std;

#include "store_testing.hpp"

namespace {

using namespace centurion::engine::store;
using std::chrono::milliseconds;

constexpr std::int64_t epoch = 1'760'000'000'000;

constexpr auto at(std::int64_t offset) -> timestamp {
  return timestamp(milliseconds(epoch + offset));
}

constexpr std::string_view definition_id  = "01990000-0000-7000-8000-000000000001";
constexpr std::string_view correlation_id = "01990000-0000-7000-8000-000000000090";

// An engine database with its repositories, and names for everything a test creates.
struct engine {
  database            connection;
  workflow_repository workflows;
  activity_repository activities;
  pool_repository     pools;
  int                 next{};

  explicit engine(std::filesystem::path const& path)
      : connection(open(path)), workflows(connection), activities(connection), pools(connection) {
  }

  static auto open(std::filesystem::path const& path) -> database {
    auto opened = database::open(options{.path_ = path, .create_ = true});
    REQUIRE(opened.has_value());
    REQUIRE(migrate(*opened).has_value());
    return std::move(*opened);
  }

  auto name() -> std::string {
    return std::format("01990000-0000-7000-8000-{:012x}", ++next + 0x100);
  }

  auto set(std::vector<pool_definition> const& definitions, std::int64_t now = 0) -> void {
    REQUIRE(pools.configure(definitions, at(now)).has_value());
  }

  auto define() -> void {
    REQUIRE(workflows
                .insert_definition(workflow_definition{.id_                    = std::string(definition_id),
                                                       .name_                  = "pool-tests",
                                                       .version_               = 1,
                                                       .source_                = "return 1\n",
                                                       .source_sha256_         = std::string(64, 'c'),
                                                       .lua_version_           = "5.5",
                                                       .engine_version_        = "1",
                                                       .capabilities_json_     = "{}",
                                                       .default_policy_json_   = "{}",
                                                       .origin_                = workflow_origin::builtin,
                                                       .created_by_session_id_ = std::nullopt,
                                                       .created_at_            = at(0)})
                .has_value());
  }

  // The admission policy of a root run, whose fingerprint binds its budget.
  static auto policy(std::int64_t deadline_ms, int concurrency) -> std::string {
    auto const fingerprint = centurion::engine::crypto::sha256_hex(
        std::format("startup_timeout=30000;idle_grace=60000;graceful_shutdown=30000;force_stop_grace=5000;input_bytes=1048576;"
                    "result_bytes=1048576;evidence_bytes=1048576;activity_concurrency={};attempt_ceiling=16;run_deadline={};"
                    "token_limit=none;",
                    concurrency, deadline_ms));
    return std::format(
        R"json({{"fingerprint":"{}","force_stop_grace_ms":5000,"graceful_shutdown_ms":30000,"idle_grace_ms":60000,"provenance":{{"activity_concurrency":"defaults","attempt_ceiling":"defaults","evidence_bytes":"defaults","force_stop_grace":"defaults","graceful_shutdown":"defaults","idle_grace":"defaults","input_bytes":"defaults","result_bytes":"defaults","run_deadline":"defaults","startup_timeout":"defaults","token_limit":"defaults"}},"startup_timeout_ms":30000,"version":1}})json",
        fingerprint);
  }

  // A running run, a root or a child of @p parent, with a deadline @p deadline_ms after its start.
  auto run(std::optional<workflow_run> const& parent = std::nullopt, std::int64_t deadline_ms = 60'000, int concurrency = 4)
      -> workflow_run {
    auto const id      = name();
    auto       created = workflows.create_run(new_workflow_run{
        .id_                    = id,
        .definition_id_         = std::string(definition_id),
        .parent_run_id_         = parent ? std::optional{parent->id_} : std::nullopt,
        .root_run_id_           = std::nullopt,
        .continued_from_run_id_ = std::nullopt,
        .history_generation_    = 0,
        .parent_command_key_    = parent ? std::optional{name()} : std::nullopt,
        .input_json_            = "{}",
        .policy_snapshot_json_  = parent ? std::string{"{}"} : policy(deadline_ms, concurrency),
        .budget_snapshot_json_ =
            parent
                ? std::string{"{}"}
                : std::format(
                      R"json({{"activity_concurrency":{},"attempt_ceiling":16,"evidence_bytes":1048576,"input_bytes":1048576,"result_bytes":1048576,"run_deadline_ms":{}}})json",
                      concurrency, deadline_ms),
        .auto_resume_          = true,
        .event_id_             = name(),
        .correlation_id_       = std::string(correlation_id),
        .started_payload_json_ = "{}",
        .created_at_           = at(0),
    });
    INFO((created ? std::string_view{} : created.error().message()));
    REQUIRE(created.has_value());
    auto const steps =
        std::array{std::pair{run_status::pending, run_status::runnable}, std::pair{run_status::runnable, run_status::running}};
    auto out = *created;
    for (auto const [from, to] : steps) {
      auto moved = workflows.transition_run(run_transition{.run_id_             = id,
                                                           .expected_status_    = from,
                                                           .expected_sequence_  = out.last_event_sequence_,
                                                           .target_status_      = to,
                                                           .result_json_        = std::nullopt,
                                                           .error_json_         = std::nullopt,
                                                           .event_id_           = name(),
                                                           .event_type_         = "workflow.status_changed",
                                                           .command_key_        = std::nullopt,
                                                           .activity_id_        = std::nullopt,
                                                           .causation_event_id_ = std::nullopt,
                                                           .correlation_id_     = std::string(correlation_id),
                                                           .payload_json_       = "{}",
                                                           .created_at_         = at(0)});
      REQUIRE(moved.has_value());
      out = std::move(*moved);
    }
    return out;
  }

  // Schedules an activity of @p type on @p owner that uses @p uses, a JSON object, or nothing when empty.
  auto schedule(workflow_run const& owner, std::string_view uses, std::int64_t now, std::string type = "work")
      -> std::expected<activity, error> {
    return activities.schedule(schedule_activity_request{
        .id_                         = name(),
        .run_id_                     = owner.id_,
        .command_key_                = name(),
        .activity_type_              = std::move(type),
        .effect_                     = activity_effect::idempotent,
        .idempotency_key_            = name(),
        .reconciliation_policy_json_ = R"json({"strategy":"fake"})json",
        .late_result_policy_json_    = R"json({"accept":false})json",
        .input_json_                 = "{}",
        .input_sha256_               = std::string(64, 'a'),
        .retry_policy_json_          = uses.empty() ? std::string{R"json({"max_attempts":3})json"}
                                                    : std::format(R"json({{"max_attempts":3,"uses":{}}})json", uses),
        .timeout_at_                 = std::nullopt,
        .expected_run_status_        = run_status::running,
        .expected_run_sequence_      = owner.last_event_sequence_,
        .event_id_                   = name(),
        .correlation_id_             = std::string(correlation_id),
        .event_payload_json_         = R"json({"schema_version":1})json",
        .created_at_                 = at(now),
    });
  }

  // A new root run with one activity: what most tests queue.
  auto queue(std::string_view uses, std::int64_t now, std::string type = "work") -> activity {
    auto scheduled = schedule(run(), uses, now, std::move(type));
    REQUIRE(scheduled.has_value());
    return *scheduled;
  }

  auto claim(std::int64_t now, std::string worker = "worker", std::int64_t lease = 30'000, std::string type = "work")
      -> std::optional<activity_claim> {
    auto claimed = activities.claim_next(claim_activity_request{.worker_id_                  = std::move(worker),
                                                                .attempt_id_                 = name(),
                                                                .now_                        = at(now),
                                                                .lease_expires_at_           = at(now + lease),
                                                                .result_bytes_reservation_   = 64U,
                                                                .evidence_bytes_reservation_ = 64U,
                                                                .served_ = testing::every_effect(std::move(type))});
    INFO((claimed ? std::string_view{} : claimed.error().message()));
    REQUIRE(claimed.has_value());
    return std::move(*claimed);
  }

  auto complete(activity_claim const& claim, std::int64_t now) -> void {
    REQUIRE(activities
                .complete(complete_activity_request{.activity_id_        = claim.activity_.id_,
                                                    .attempt_id_         = claim.attempt_.id_,
                                                    .worker_id_          = claim.attempt_.worker_id_,
                                                    .lease_generation_   = claim.activity_.lease_generation_,
                                                    .result_json_        = "{}",
                                                    .event_id_           = name(),
                                                    .correlation_id_     = std::string(correlation_id),
                                                    .event_payload_json_ = R"json({"schema_version":1,"result":{}})json",
                                                    .completed_at_       = at(now)})
                .has_value());
  }

  auto fail(activity_claim const& claim, std::int64_t now, std::optional<std::int64_t> retry_at) -> void {
    REQUIRE(activities
                .fail(fail_activity_request{.activity_id_        = claim.activity_.id_,
                                            .attempt_id_         = claim.attempt_.id_,
                                            .worker_id_          = claim.attempt_.worker_id_,
                                            .lease_generation_   = claim.activity_.lease_generation_,
                                            .error_class_        = "unavailable",
                                            .error_message_      = "unavailable",
                                            .error_json_         = R"json({"code":"unavailable","retryable":true})json",
                                            .timer_id_           = retry_at ? std::optional{name()} : std::nullopt,
                                            .retry_at_           = retry_at ? std::optional{at(*retry_at)} : std::nullopt,
                                            .event_id_           = name(),
                                            .correlation_id_     = std::string(correlation_id),
                                            .event_payload_json_ = R"json({"schema_version":1,"error":{}})json",
                                            .failed_at_          = at(now)})
                .has_value());
  }

  auto ask(std::string id, std::vector<pool_use> uses, std::int64_t now, std::int64_t lease = 30'000) -> pool_request_state {
    auto asked = pools.request(pool_request{.holder_id_        = std::move(id),
                                            .label_            = "a command",
                                            .uses_             = std::move(uses),
                                            .now_              = at(now),
                                            .lease_expires_at_ = at(now + lease)});
    INFO((asked ? std::string_view{} : asked.error().message()));
    REQUIRE(asked.has_value());
    return *asked;
  }

  auto pool(std::string_view named, std::int64_t now) -> pool_state {
    auto listed = pools.list(at(now));
    REQUIRE(listed.has_value());
    auto const found = std::ranges::find(*listed, named, &pool_state::name_);
    REQUIRE(found != listed->end());
    return *found;
  }

  // The run's deadline, in milliseconds after its start.
  auto deadline(workflow_run const& owner) -> std::int64_t {
    auto budget = activities.resource_budget(owner.id_);
    REQUIRE((budget.has_value() && budget->has_value()));
    return (**budget).run_deadline_at_->time_since_epoch().count() - epoch;
  }
};

} // namespace

TEST_CASE("no more slots are held than a pool's capacity, and one that uses none is claimed past a full pool", "[store][pool]") {
  testing::memory_database file("pool");
  engine                   e(file.database_path());
  e.define();
  e.set({{.name_ = "build", .capacity_ = 1}});
  auto const first  = e.queue(R"({"build":1})", 1);
  auto const second = e.queue(R"({"build":1})", 2);
  auto const plain  = e.queue("", 3);

  auto const one = e.claim(10);
  REQUIRE(one);
  CHECK(one->activity_.id_ == first.id_);
  auto const other = e.claim(11);
  REQUIRE(other);
  CHECK(other->activity_.id_ == plain.id_);
  CHECK_FALSE(e.claim(12));

  auto const full = e.pool("build", 13);
  CHECK(full.held_ == 1);
  REQUIRE(full.holders_.size() == 1);
  CHECK(full.holders_.front().activity_id_ == first.id_);
  REQUIRE(full.waiters_.size() == 1);
  CHECK(full.waiters_.front().activity_id_ == second.id_);
  CHECK(full.waiters_.front().waits_for_slot_);

  e.complete(*one, 20);
  auto const next = e.claim(21);
  REQUIRE(next);
  CHECK(next->activity_.id_ == second.id_);
}

TEST_CASE("nothing passes an older request, so one for every slot is not starved", "[store][pool]") {
  testing::memory_database file("pool");
  engine                   e(file.database_path());
  e.define();
  e.set({{.name_ = "build", .capacity_ = 4}});
  e.queue(R"({"build":1})", 1);
  auto const all   = e.queue(R"({"build":4})", 2);
  auto const small = e.queue(R"({"build":1})", 3);

  auto const one = e.claim(10);
  REQUIRE(one);
  CHECK_FALSE(e.claim(11));
  CHECK(e.ask("outside", {{.pool_ = "build", .slots_ = 1}}, 12) == pool_request_state::waiting);
  e.complete(*one, 20);
  auto const large = e.claim(21);
  REQUIRE(large);
  CHECK(large->activity_.id_ == all.id_);
  e.complete(*large, 30);
  auto const last = e.claim(31);
  REQUIRE(last);
  CHECK(last->activity_.id_ == small.id_);
  CHECK(e.pools.state("outside") == pool_request_state::held);
}

TEST_CASE("a request that waits for something else than a slot holds nothing back", "[store][pool]") {
  testing::memory_database file("pool");
  engine                   e(file.database_path());
  e.define();
  e.set({{.name_ = "build", .capacity_ = 2}});

  SECTION("no worker serves its type") {
    auto const unserved = e.queue(R"({"build":2})", 1, "nobody");
    auto const served   = e.queue(R"({"build":1})", 2);
    auto const claimed  = e.claim(10);
    REQUIRE(claimed);
    CHECK(claimed->activity_.id_ == served.id_);
    CHECK_FALSE(e.pool("build", 11).waiters_.front().waits_for_slot_);
  }
  SECTION("its retry backs off") {
    auto const retried = e.queue(R"({"build":2})", 1);
    auto const behind  = e.queue(R"({"build":1})", 2);
    auto const claimed = e.claim(10);
    REQUIRE(claimed);
    e.fail(*claimed, 20, 5'000);
    CHECK(e.pool("build", 21).held_ == 0);
    auto const next = e.claim(22);
    REQUIRE(next);
    CHECK(next->activity_.id_ == behind.id_);
    REQUIRE(e.activities.fire_due_timers(at(5'000)).has_value());
    // Back in line, behind what queued while it backed off.
    CHECK(e.pool("build", 5'001).waiters_.front().activity_id_ == retried.id_);
  }
  SECTION("its run is at its own concurrency ceiling") {
    auto const owner = e.run(std::nullopt, 60'000, 1);
    REQUIRE(e.schedule(owner, "", 1).has_value());
    auto const running = e.claim(2);
    REQUIRE(running);
    auto const child = e.run(owner);
    REQUIRE(e.schedule(child, R"({"build":2})", 3).has_value());
    CHECK(e.ask("outside", {{.pool_ = "build", .slots_ = 1}}, 10) == pool_request_state::held);
    CHECK_FALSE(e.pool("build", 11).waiters_.front().waits_for_slot_);
    // Another run's activity is claimed past it, with the slot it leaves free.
    REQUIRE(e.pools.release("outside", at(12)).has_value());
    auto const other = e.queue(R"({"build":1})", 14);
    auto const next  = e.claim(15);
    REQUIRE(next);
    CHECK(next->activity_.id_ == other.id_);
  }
}

TEST_CASE("a run at its own ceiling does not keep another run's activity from being claimed", "[store][activity]") {
  testing::memory_database file("pool");
  engine                   e(file.database_path());
  e.define();

  SECTION("its concurrency ceiling") {
    auto const full = e.run(std::nullopt, 60'000, 1);
    for (int index = 0; index != 200; ++index) {
      REQUIRE(e.schedule(e.run(full), "", 1).has_value());
    }
    auto const other = e.queue("", 2);
    REQUIRE(e.claim(10));
    auto const next = e.claim(11);
    REQUIRE(next);
    CHECK(next->activity_.id_ == other.id_);
    CHECK_FALSE(e.claim(12));
  }
  SECTION("its bytes are all reserved") {
    auto const full = e.run();
    REQUIRE(e.schedule(e.run(full), "", 1).has_value());
    REQUIRE(e.schedule(e.run(full), "", 1).has_value());
    auto const other = e.queue("", 2);
    auto const all   = e.activities.claim_next(claim_activity_request{.worker_id_                  = "worker",
                                                                      .attempt_id_                 = e.name(),
                                                                      .now_                        = at(10),
                                                                      .lease_expires_at_           = at(30'010),
                                                                      .result_bytes_reservation_   = 1'048'576U,
                                                                      .evidence_bytes_reservation_ = 64U,
                                                                      .served_ = testing::every_effect("work")});
    REQUIRE((all.has_value() && all->has_value()));
    auto const next = e.claim(11);
    REQUIRE(next);
    CHECK(next->activity_.id_ == other.id_);
  }
}

TEST_CASE("a worker whose lane for a type is full holds nothing back with a request of that type", "[store][pool]") {
  testing::memory_database file("pool");
  engine                   e(file.database_path());
  e.define();
  e.set({{.name_ = "build", .capacity_ = 2}});
  e.queue("", 1);
  e.queue(R"({"build":2})", 2);
  auto lane = testing::every_effect("work");
  for (auto& served : lane) {
    served.max_running_ = 1U;
  }
  auto const claim = [&e, &lane](std::int64_t now) {
    auto claimed = e.activities.claim_next(claim_activity_request{.worker_id_                  = "worker",
                                                                  .attempt_id_                 = e.name(),
                                                                  .now_                        = at(now),
                                                                  .lease_expires_at_           = at(now + 30'000),
                                                                  .result_bytes_reservation_   = 64U,
                                                                  .evidence_bytes_reservation_ = 64U,
                                                                  .served_                     = lane});
    REQUIRE(claimed.has_value());
    return claimed->has_value();
  };
  REQUIRE(claim(10));
  CHECK_FALSE(claim(11));
  CHECK(e.ask("outside", {{.pool_ = "build", .slots_ = 1}}, 12) == pool_request_state::held);
}

TEST_CASE("a lost worker's slots are free once its lease is recovered", "[store][pool]") {
  testing::memory_database file("pool");
  engine                   e(file.database_path());
  e.define();
  e.set({{.name_ = "build", .capacity_ = 1}});
  auto const lost = e.queue(R"({"build":1})", 1);
  e.queue(R"({"build":1})", 2);
  REQUIRE(e.claim(10, "lost", 100));
  CHECK_FALSE(e.claim(50));
  REQUIRE(e.activities.recover_expired(at(200)).has_value());
  auto const claimed = e.claim(201);
  REQUIRE(claimed);
  // The recovered activity kept its place, ahead of the one that queued after it.
  CHECK(claimed->activity_.id_ == lost.id_);
  CHECK(e.pool("build", 202).held_ == 1);
}

TEST_CASE("an activity keeps one request however many attempts it takes, with all it waited", "[store][pool]") {
  testing::memory_database file("pool");
  engine                   e(file.database_path());
  e.define();
  e.set({{.name_ = "build", .capacity_ = 1}});
  REQUIRE(e.ask("outside", {{.pool_ = "build", .slots_ = 1}}, 0, 100'000) == pool_request_state::held);
  auto const only = e.queue(R"({"build":1})", 0);
  // A worker says it serves the type, so what follows is a wait for a slot.
  CHECK_FALSE(e.claim(0, "worker", 100'000));
  REQUIRE(e.pools.release("outside", at(1'000)).has_value());
  auto const first = e.claim(1'000);
  REQUIRE(first);
  e.fail(*first, 1'100, 1'200);
  REQUIRE(e.ask("again", {{.pool_ = "build", .slots_ = 1}}, 1'100, 100'000) == pool_request_state::held);
  REQUIRE(e.activities.fire_due_timers(at(1'200)).has_value());
  REQUIRE(e.activities.settle_pools(at(1'200)).has_value());
  REQUIRE(e.pools.release("again", at(1'800)).has_value());
  REQUIRE(e.claim(1'800, "worker", 100));
  REQUIRE(e.activities.recover_expired(at(2'000)).has_value());
  REQUIRE(e.claim(2'001));

  sqlite3_stmt* row = nullptr;
  REQUIRE(sqlite3_prepare_v2(e.connection.native_handle(),
                             "SELECT count(*), sum(waited_ms + earlier_waited_ms) FROM pool_requests WHERE activity_id = ?1", -1,
                             &row, nullptr) == SQLITE_OK);
  REQUIRE(sqlite3_bind_text(row, 1, only.id_.c_str(), -1, nullptr) == SQLITE_OK);
  REQUIRE(sqlite3_step(row) == SQLITE_ROW);
  CHECK(sqlite3_column_int64(row, 0) == 1);
  CHECK(sqlite3_column_int64(row, 1) == 1'000 + 600);
  sqlite3_finalize(row);
}

TEST_CASE("waiting for a slot uses no attempt and starts none of its deadlines", "[store][pool]") {
  testing::memory_database file("pool");
  engine                   e(file.database_path());
  e.define();
  e.set({{.name_ = "build", .capacity_ = 1}});
  REQUIRE(e.ask("outside", {{.pool_ = "build", .slots_ = 1}}, 0, 10'000'000) == pool_request_state::held);
  auto const waiting = e.queue(R"({"build":1})", 1);
  for (auto const now : {10, 60'000, 3'600'000}) {
    CHECK_FALSE(e.claim(now, "worker", 4'000'000));
  }
  auto const before = e.activities.find(waiting.id_);
  REQUIRE((before.has_value() && before->has_value()));
  CHECK((**before).status_ == activity_status::pending);
  CHECK((**before).attempt_count_ == 0);
  CHECK_FALSE((**before).lease_expires_at_);
  CHECK(e.activities.attempts(waiting.id_).value().empty());

  REQUIRE(e.pools.release("outside", at(3'600'001)).has_value());
  auto const claimed = e.claim(3'600'002, "worker", 100);
  REQUIRE(claimed);
  CHECK(claimed->attempt_.ordinal_ == 1);
  CHECK(claimed->attempt_.started_at_ == at(3'600'002));
  CHECK(claimed->activity_.lease_expires_at_ == at(3'600'102));
}

TEST_CASE("a wait for a slot moves the run's deadline, once for waits that overlap", "[store][pool]") {
  testing::memory_database file("pool");
  engine                   e(file.database_path());
  e.define();
  e.set({{.name_ = "build", .capacity_ = 1}});
  REQUIRE(e.ask("outside", {{.pool_ = "build", .slots_ = 1}}, 0, 100'000) == pool_request_state::held);
  auto const owner = e.run(std::nullopt, 1'000);
  auto const child = e.run(owner);
  REQUIRE(e.schedule(owner, R"({"build":1})", 0).has_value());
  REQUIRE(e.schedule(child, R"({"build":1})", 0).has_value());
  CHECK_FALSE(e.claim(100));

  // Both wait long past the deadline, and the run does not fail for it, also for what needs no slot.
  REQUIRE(e.schedule(e.run(owner), "", 5'000).has_value());
  auto const free = e.claim(5'000);
  REQUIRE(free);
  CHECK_FALSE(free->refusal_);
  e.complete(*free, 5'001);
  REQUIRE(e.pools.release("outside", at(6'100)).has_value());
  auto const first = e.claim(6'100);
  REQUIRE(first);
  CHECK_FALSE(first->refusal_);
  // The second still waits, so the clock still stands.
  CHECK(e.deadline(owner) == 1'000);
  e.complete(*first, 8'100);
  auto const second = e.claim(8'100);
  REQUIRE(second);
  CHECK_FALSE(second->refusal_);
  // Waited from 100 to 8100, however many waited: 8000 ms, once.
  CHECK(e.deadline(owner) == 9'000);
}

TEST_CASE("time that is not a wait for a slot does not move the deadline", "[store][pool]") {
  testing::memory_database file("pool");
  engine                   e(file.database_path());
  e.define();
  e.set({{.name_ = "build", .capacity_ = 1}});
  auto const owner = e.run(std::nullopt, 10'000);
  REQUIRE(e.schedule(owner, R"({"build":1})", 0).has_value());
  auto const claimed = e.claim(3'000);
  REQUIRE(claimed);
  e.fail(*claimed, 4'000, 6'000);
  REQUIRE(e.activities.fire_due_timers(at(6'000)).has_value());
  REQUIRE(e.claim(7'000));
  CHECK(e.deadline(owner) == 10'000);
}

TEST_CASE("an outside caller waits its turn and frees its slot and place when it is gone", "[store][pool]") {
  testing::memory_database file("pool");
  engine                   e(file.database_path());
  e.define();
  e.set({{.name_ = "build", .capacity_ = 1}});
  CHECK(e.ask("first", {{.pool_ = "build", .slots_ = 1}}, 0, 100) == pool_request_state::held);
  CHECK(e.ask("second", {{.pool_ = "build", .slots_ = 1}}, 1, 100) == pool_request_state::waiting);
  CHECK(e.ask("third", {{.pool_ = "build", .slots_ = 1}}, 2, 1'000) == pool_request_state::waiting);
  REQUIRE(e.pools.renew("second", at(50), at(300)).has_value());

  auto const held = e.pool("build", 60);
  REQUIRE(held.holders_.size() == 1);
  CHECK(held.holders_.front().label_ == "a command");
  CHECK(held.waiters_.size() == 2);

  // The first stops renewing: its lease runs out and the next in line has the slot.
  CHECK(e.pools.renew("third", at(150), at(1'000)) == pool_request_state::waiting);
  CHECK(e.pools.state("second") == pool_request_state::held);
  CHECK_FALSE(e.pools.state("first").has_value());
  REQUIRE(e.pools.release("second", at(160)).has_value());
  CHECK(e.pools.state("third") == pool_request_state::held);
}

TEST_CASE("a request with a connected caller outlives a stall longer than its lease", "[store][pool]") {
  testing::memory_database file("pool");
  engine                   e(file.database_path());
  e.define();
  e.set({{.name_ = "build", .capacity_ = 1}});
  auto const build = std::vector<pool_use>{{.pool_ = "build", .slots_ = 1}};
  REQUIRE(e.ask("holder", build, 0, 100) == pool_request_state::held);
  REQUIRE(e.ask("next", build, 1, 100) == pool_request_state::waiting);
  REQUIRE(e.ask("gone", build, 2, 100) == pool_request_state::waiting);
  REQUIRE(e.pools.attend("holder", milliseconds{100}).has_value());
  REQUIRE(e.pools.attend("next", milliseconds{100}).has_value());

  // Nothing ran for ten leases, and then something does: the attended keep their slot and place.
  REQUIRE(e.activities.settle_pools(at(1'000)).has_value());
  CHECK(e.pools.state("holder") == pool_request_state::held);
  CHECK(e.pools.state("next") == pool_request_state::waiting);
  CHECK_FALSE(e.pools.state("gone").has_value());

  SECTION("an orderly stop frees the places in line and leaves the slots to their leases") {
    REQUIRE(e.pools.abandon(std::vector<std::string>{"holder", "next"}, at(1'010)).has_value());
    CHECK(e.pools.state("holder") == pool_request_state::held);
    CHECK_FALSE(e.pools.state("next").has_value());
    REQUIRE(e.activities.settle_pools(at(1'100)).has_value());
    CHECK_FALSE(e.pools.state("holder").has_value());
  }
  SECTION("a released request is gone") {
    REQUIRE(e.pools.release("holder", at(1'010)).has_value());
    CHECK_FALSE(e.pools.state("holder").has_value());
    CHECK(e.pools.state("next") == pool_request_state::held);
  }
}

TEST_CASE("a release that can't be written still lets the lease end the request", "[store][pool]") {
  testing::file_database file("pool");
  engine                 e(file.database_path());
  e.define();
  e.set({{.name_ = "build", .capacity_ = 1}});
  auto daemon = database::open(options{.path_ = file.database_path(), .busy_timeout_ = milliseconds{20}, .create_ = false});
  REQUIRE(daemon.has_value());
  pool_repository     pools(*daemon);
  activity_repository activities(*daemon);
  REQUIRE(pools
              .request(pool_request{.holder_id_        = "gone",
                                    .label_            = "a command",
                                    .uses_             = {{.pool_ = "build", .slots_ = 1}},
                                    .now_              = at(0),
                                    .lease_expires_at_ = at(100)})
              .has_value());
  REQUIRE(pools.attend("gone", milliseconds{100}).has_value());
  auto const stop = GENERATE(false, true);

  // Another process holds the database for longer than the daemon waits.
  REQUIRE(sqlite3_exec(e.connection.native_handle(), "BEGIN IMMEDIATE", nullptr, nullptr, nullptr) == SQLITE_OK);
  if (stop) {
    CHECK_FALSE(pools.abandon(std::vector<std::string>{"gone"}, at(10)).has_value());
  } else {
    CHECK_FALSE(pools.release("gone", at(10)).has_value());
  }
  REQUIRE(sqlite3_exec(e.connection.native_handle(), "COMMIT", nullptr, nullptr, nullptr) == SQLITE_OK);

  REQUIRE(activities.settle_pools(at(10'000)).has_value());
  CHECK_FALSE(pools.state("gone").has_value());
}

TEST_CASE("a step waiting for a taken slot stops its run's clock while every worker is full", "[store][pool]") {
  testing::memory_database file("pool");
  engine                   e(file.database_path());
  e.define();
  e.set({{.name_ = "build", .capacity_ = 2}});
  REQUIRE(e.ask("outside", {{.pool_ = "build", .slots_ = 1}}, 0, 100'000) == pool_request_state::held);
  auto const owner = e.run(std::nullopt, 1'000);
  REQUIRE(e.schedule(owner, R"({"build":2})", 0).has_value());
  CHECK_FALSE(e.claim(0, "worker", 100'000));
  REQUIRE(e.activities.mark_pool_worker_full("worker").has_value());
  REQUIRE(e.activities.settle_pools(at(10)).has_value());
  CHECK(e.pool("build", 10).waiters_.front().waits_for_slot_);
  // It holds nothing back meanwhile: the free slot goes to one that asked after it.
  CHECK(e.ask("later", {{.pool_ = "build", .slots_ = 1}}, 20, 100'000) == pool_request_state::held);
  REQUIRE(e.pools.release("later", at(30)).has_value());
  REQUIRE(e.pools.release("outside", at(5'000)).has_value());
  auto const claimed = e.claim(5'001, "worker", 100'000);
  REQUIRE(claimed);
  CHECK_FALSE(claimed->refusal_);
  CHECK(e.deadline(owner) == 6'000);
}

TEST_CASE("a slot granted outside a run stops the clock of an older step only full workers serve", "[store][pool]") {
  testing::memory_database file("pool");
  engine                   e(file.database_path());
  e.define();
  e.set({{.name_ = "build", .capacity_ = 1}});
  CHECK_FALSE(e.claim(0, "worker", 100'000));
  REQUIRE(e.activities.mark_pool_worker_full("worker").has_value());
  auto const owner = e.run(std::nullopt, 1'000);
  REQUIRE(e.schedule(owner, R"({"build":1})", 0).has_value());
  REQUIRE(e.ask("outside", {{.pool_ = "build", .slots_ = 1}}, 10, 100'000) == pool_request_state::held);
  // Nothing settles the queue again until the caller is done.
  REQUIRE(e.pools.release("outside", at(5'000)).has_value());
  auto const claimed = e.claim(5'001, "worker", 100'000);
  REQUIRE(claimed);
  CHECK_FALSE(claimed->refusal_);
  CHECK(e.deadline(owner) == 5'990);
}

TEST_CASE("a claim and the pools' queue judge a run's bytes by the same reservation", "[store][pool]") {
  testing::memory_database file("pool");
  engine                   e(file.database_path());
  e.define();
  e.set({{.name_ = "build", .capacity_ = 1}});
  // With a ceiling of one attempt, an attempt's default share is every byte, which no longer fits after the first.
  auto const owner = e.run(std::nullopt, 60'000, 1);
  REQUIRE(e.schedule(e.run(owner), "", 1).has_value());
  auto const first = e.claim(2);
  REQUIRE(first);
  e.complete(*first, 3);
  REQUIRE(e.ask("outside", {{.pool_ = "build", .slots_ = 1}}, 4, 100'000) == pool_request_state::held);
  REQUIRE(e.schedule(e.run(owner), R"({"build":1})", 5).has_value());
  CHECK_FALSE(e.claim(10));
  CHECK(e.pool("build", 11).waiters_.front().waits_for_slot_);
  REQUIRE(e.pools.release("outside", at(20)).has_value());
  auto const claimed = e.claim(21);
  REQUIRE(claimed);
  CHECK_FALSE(claimed->refusal_);
  CHECK(e.pool("build", 22).held_ == 1);
}

TEST_CASE("the pools' migration applied again keeps every activity to its pools", "[store][pool][schema]") {
  testing::memory_database file("pool");
  engine                   e(file.database_path());
  e.define();
  e.set({{.name_ = "build", .capacity_ = 1}});
  e.queue(R"({"build":1})", 1);
  auto const retried = e.queue(R"({"build":1})", 2);
  auto const waiting = e.queue(R"({"build":1})", 3);
  auto const first   = e.claim(10);
  REQUIRE(first);
  e.fail(*first, 11, 1'000);
  auto const second = e.claim(12);
  REQUIRE(second);
  REQUIRE(second->activity_.id_ == retried.id_);

  auto migrations = engine_migrations();
  REQUIRE(migrations.has_value());
  REQUIRE(migrations->revert(e.connection).has_value());
  REQUIRE(migrate(e.connection).has_value());
  e.set({{.name_ = "build", .capacity_ = 1}}, 20);

  // The running one holds its slot again, so nothing else starts until it ends.
  CHECK(e.pool("build", 21).held_ == 1);
  CHECK_FALSE(e.claim(22));
  e.complete(*second, 23);
  auto const third = e.claim(24);
  REQUIRE(third);
  CHECK(third->activity_.id_ == waiting.id_);
  e.complete(*third, 25);
  REQUIRE(e.activities.fire_due_timers(at(1'000)).has_value());
  REQUIRE(e.claim(1'001));
  CHECK(e.pool("build", 1'002).held_ == 1);
}

TEST_CASE("a request for two pools takes both or neither, so two cannot deadlock", "[store][pool]") {
  testing::memory_database file("pool");
  engine                   e(file.database_path());
  e.define();
  e.set({{.name_ = "a", .capacity_ = 1}, {.name_ = "b", .capacity_ = 1}});
  auto const one   = e.queue(R"({"a":1,"b":1})", 1);
  auto const two   = e.queue(R"({"a":1,"b":1})", 2);
  auto const first = e.claim(10);
  REQUIRE(first);
  CHECK(first->activity_.id_ == one.id_);
  CHECK_FALSE(e.claim(11));
  e.complete(*first, 20);
  auto const second = e.claim(21);
  REQUIRE(second);
  CHECK(second->activity_.id_ == two.id_);
}

TEST_CASE("a lowered capacity leaves holders their slots and fails what can never fit", "[store][pool]") {
  testing::memory_database file("pool");
  engine                   e(file.database_path());
  e.define();
  e.set({{.name_ = "build", .capacity_ = 3}});
  e.queue(R"({"build":2})", 1);
  e.queue(R"({"build":3})", 2);
  auto const holder = e.claim(10);
  REQUIRE(holder);
  CHECK(e.ask("outside", {{.pool_ = "build", .slots_ = 3}}, 11) == pool_request_state::waiting);
  e.set({{.name_ = "build", .capacity_ = 1}}, 12);
  CHECK(e.pool("build", 13).held_ == 2);
  CHECK_FALSE(e.pools.state("outside").has_value());
  auto const refused = e.claim(14);
  REQUIRE(refused);
  REQUIRE(refused->refusal_);
  CHECK(refused->refusal_->ceiling_ == "pool_capacity");
  CHECK(e.pool("build", 15).held_ == 2);
}

TEST_CASE("a call that asks a pool for what it cannot have is not scheduled", "[store][pool]") {
  testing::memory_database file("pool");
  engine                   e(file.database_path());
  e.define();
  e.set({{.name_ = "build", .capacity_ = 2}});
  CHECK_FALSE(e.schedule(e.run(), R"({"nothing":1})", 1).has_value());
  CHECK_FALSE(e.schedule(e.run(), R"({"build":3})", 2).has_value());
  CHECK_FALSE(e.schedule(e.run(), R"({"build":0})", 3).has_value());
  CHECK(e.schedule(e.run(), R"({"build":2})", 4).has_value());
}

TEST_CASE("workers competing on one database never hold more than the capacity", "[store][pool][contention]") {
  testing::file_database file("pool");
  constexpr int          activities = 24;
  constexpr int          capacity   = 3;
  {
    engine e(file.database_path());
    e.define();
    e.set({{.name_ = "build", .capacity_ = capacity}});
    for (auto index = 0; index < activities; ++index) {
      e.queue(index % 3 == 0 ? R"({"build":2})" : R"({"build":1})", 1);
    }
  }
  std::atomic<int>  most{0};
  std::atomic<int>  done{0};
  std::atomic<bool> broken{false};
  std::mutex        why_mutex;
  std::string       why;
  auto const        broke = [&](std::string_view what) {
    auto const lock = std::scoped_lock{why_mutex};
    why             = what;
    broken          = true;
  };
  {
    std::vector<std::jthread> workers;
    for (auto worker = 0; worker < 6; ++worker) {
      workers.emplace_back([&, worker] {
        auto opened = database::open(options{.path_ = file.database_path(), .create_ = false});
        if (!opened) {
          broke(opened.error().message());
          return;
        }
        activity_repository repository(*opened);
        for (auto round = 0; done < activities && !broken && round < 20'000; ++round) {
          auto const attempt = std::format("01990000-0000-7000-8000-{:04x}{:08x}", worker + 1, round);
          auto const event   = std::format("01990000-0000-7000-9000-{:04x}{:08x}", worker + 1, round);
          auto       claimed = repository.claim_next(claim_activity_request{.worker_id_        = std::format("worker-{}", worker),
                                                                            .attempt_id_       = attempt,
                                                                            .now_              = at(10),
                                                                            .lease_expires_at_ = at(600'000),
                                                                            .result_bytes_reservation_   = 64U,
                                                                            .evidence_bytes_reservation_ = 64U,
                                                                            .served_ = testing::every_effect("work")});
          if (!claimed || !*claimed) {
            // As an idle worker waits, so writers are not starved of the lock.
            std::this_thread::sleep_for(std::chrono::milliseconds{2});
            continue;
          }
          auto const&     claim = **claimed;
          pool_repository pools(*opened);
          auto            listed = pools.list(at(10));
          if (!listed) {
            broke(listed.error().message());
          } else if (listed->front().held_ > capacity) {
            broke("more slots held than the capacity");
          } else {
            most = std::max(most.load(), static_cast<int>(listed->front().held_));
          }
          // The attempt runs a while, so that others claim beside it.
          std::this_thread::sleep_for(std::chrono::milliseconds{5});
          auto const settle = complete_activity_request{.activity_id_        = claim.activity_.id_,
                                                        .attempt_id_         = claim.attempt_.id_,
                                                        .worker_id_          = claim.attempt_.worker_id_,
                                                        .lease_generation_   = claim.activity_.lease_generation_,
                                                        .result_json_        = "{}",
                                                        .event_id_           = event,
                                                        .correlation_id_     = std::string(correlation_id),
                                                        .event_payload_json_ = R"json({"schema_version":1,"result":{}})json",
                                                        .completed_at_       = at(20)};
          // A writer that finds the database locked tries again.
          auto completed = repository.complete(settle);
          for (auto again = 0; !completed && completed.error().message().find("locked") != std::string_view::npos && again < 20;
               ++again) {
            completed = repository.complete(settle);
          }
          if (completed) {
            ++done;
          } else {
            broke(completed.error().message());
          }
        }
      });
    }
  }
  INFO(why);
  CHECK_FALSE(broken);
  CHECK(done == activities);
  CHECK(most <= capacity);
  CHECK(most > 1);
}

TEST_CASE("cancelling and timing out give a slot and a place in line back", "[store][pool]") {
  testing::memory_database file("pool");
  engine                   e(file.database_path());
  e.define();
  e.set({{.name_ = "build", .capacity_ = 1}});
  auto const running = e.queue(R"({"build":1})", 1);
  auto const waiting = e.queue(R"({"build":1})", 2);
  REQUIRE(e.claim(10));
  auto const cancel = [&e](activity const& target, std::int64_t now) {
    REQUIRE(e.activities
                .cancel(cancel_activity_request{.activity_id_        = target.id_,
                                                .reason_             = "no longer wanted",
                                                .event_id_           = e.name(),
                                                .correlation_id_     = std::string(correlation_id),
                                                .event_payload_json_ = R"json({"schema_version":1})json",
                                                .cancelled_at_       = at(now)})
                .has_value());
  };
  cancel(waiting, 20);
  CHECK(e.pool("build", 21).waiters_.empty());
  cancel(running, 30);
  CHECK(e.pool("build", 31).held_ == 0);
  CHECK(e.pool("build", 31).holders_.empty());
}

TEST_CASE("a restart in a wait loses nothing", "[store][pool]") {
  testing::file_database file("pool");
  std::string            owner_id;
  workflow_run           owner;
  int                    used{};
  {
    engine e(file.database_path());
    e.define();
    e.set({{.name_ = "build", .capacity_ = 1}});
    REQUIRE(e.ask("outside", {{.pool_ = "build", .slots_ = 1}}, 0, 2'000) == pool_request_state::held);
    owner = e.run(std::nullopt, 1'000);
    REQUIRE(e.schedule(owner, R"({"build":1})", 0).has_value());
    CHECK_FALSE(e.claim(100));
    used = e.next;
    // The scheduler wakes when the outside caller's lease runs out.
    auto const wake = e.activities.next_deadline();
    REQUIRE(wake.has_value());
    CHECK(*wake == at(2'000));
  }
  engine e(file.database_path());
  e.next             = used;
  auto const claimed = e.claim(5'000);
  REQUIRE(claimed);
  CHECK_FALSE(claimed->refusal_);
  CHECK(e.deadline(owner) == 1'000 + 4'900);
}

TEST_CASE("a scheduler wakes to say again what it serves while something waits", "[store][pool]") {
  testing::memory_database file("pool");
  engine                   e(file.database_path());
  e.define();
  e.set({{.name_ = "build", .capacity_ = 1}});
  REQUIRE(e.ask("outside", {{.pool_ = "build", .slots_ = 1}}, 0, 500'000) == pool_request_state::held);
  auto const first = e.queue(R"({"build":1})", 1);
  CHECK_FALSE(e.claim(10, "worker", 30'000));
  auto const wake = e.activities.next_deadline();
  REQUIRE(wake.has_value());
  CHECK(*wake == at(30'010));
  CHECK_FALSE(e.claim(30'010, "worker", 30'000));
  CHECK(e.pool("build", 30'011).waiters_.front().waits_for_slot_);
  // A later caller does not pass the activity, though more than a lease has gone by.
  CHECK(e.ask("later", {{.pool_ = "build", .slots_ = 1}}, 40'000, 500'000) == pool_request_state::waiting);
  REQUIRE(e.pools.release("outside", at(45'000)).has_value());
  CHECK(e.pools.state("later") == pool_request_state::waiting);
  auto const claimed = e.claim(45'002);
  REQUIRE(claimed);
  CHECK(claimed->activity_.id_ == first.id_);
}
