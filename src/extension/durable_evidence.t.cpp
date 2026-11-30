// Verifies the value-typed evidence view, process-ownership classification, and reconciliation.
// Most of this suite runs with no database at all, which is the point: a reconciler receives
// committed knowledge as values and never receives execution-state access. The database-backed
// cases prove the same view is what `load_evidence` produces, and that accepting a proven outcome
// happens exactly once because terminal acceptance stays separately fenced from evidence.
#include <catch2/catch_test_macros.hpp>
#include <sqlite3.h>

import centurion.engine.activity;
import centurion.engine.crypto;
import centurion.engine.extension;
import centurion.engine.store;
import std;

#include "../store/store_testing.hpp"

namespace {

namespace ext = centurion::engine::extension;
namespace st  = centurion::engine::store;

constexpr auto at(std::int64_t offset) -> st::timestamp {
  return st::timestamp(std::chrono::milliseconds(1'792'000'000'000 + offset));
}

auto record_uuid(std::uint64_t value) -> std::string {
  return std::format("019f0000-0000-7000-8000-{:012x}", value);
}

/** @brief Build a committed record directly, so the view can be exercised without a database. */
auto committed(std::uint64_t id, std::string attempt_id, std::string operation_key, st::effect_record_kind kind, bool terminal,
               st::effect_record_disposition disposition, std::int64_t offset,
               std::optional<st::effect_process_identity> identity = std::nullopt,
               std::optional<std::string>                 staged   = std::nullopt) -> st::activity_effect_record {
  const std::string content = std::format(R"json({{"key":"{}"}})json", operation_key);
  return st::activity_effect_record{
      .id_                      = record_uuid(id),
      .activity_id_             = record_uuid(0x10),
      .attempt_id_              = std::move(attempt_id),
      .operation_key_           = std::move(operation_key),
      .kind_                    = kind,
      .content_json_            = content,
      .content_sha256_          = centurion::engine::crypto::sha256_hex(content),
      .cancellation_generation_ = 0,
      .lease_generation_        = 1,
      .disposition_             = disposition,
      .terminal_                = terminal,
      .process_identity_        = std::move(identity),
      .staged_object_key_       = std::move(staged),
      .published_at_            = at(offset),
  };
}

auto admitted_intent(std::uint64_t id, std::string attempt_id, std::int64_t offset) -> st::activity_effect_record {
  return committed(id, std::move(attempt_id), "spawn:build", st::effect_record_kind::intent, false,
                   st::effect_record_disposition::admitted, offset);
}

constexpr auto sample_identity(std::int64_t pid = 4242, std::string_view token = "boot-7:191919",
                               std::string_view group = "pgid-4242") -> st::effect_process_identity {
  return st::effect_process_identity{.pid_ = pid, .start_token_ = std::string(token), .process_group_ = std::string(group)};
}

auto claim_of(std::string_view identity_operation = "spawn:build", st::effect_process_identity identity = sample_identity())
    -> ext::process_claim {
  return ext::process_claim{.identity_ = std::move(identity), .operation_key_ = std::string(identity_operation)};
}

class evidence_workspace {
  std::filesystem::path _path;

public:
  explicit evidence_workspace(std::string_view name)
      : _path(std::filesystem::temp_directory_path() /
              std::format("centurion-ext-evidence-{}-{}", name, std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::filesystem::create_directories(_path);
  }

  ~evidence_workspace() {
    std::error_code ignored;
    std::filesystem::remove_all(_path, ignored);
  }

  evidence_workspace(const evidence_workspace&)                    = delete;
  auto operator=(const evidence_workspace&) -> evidence_workspace& = delete;

  [[nodiscard]] auto database_path() const -> std::filesystem::path {
    return _path / "centurion.db";
  }
};

auto open_migrated(const std::filesystem::path& path) -> st::database {
  auto connection = st::database::open(st::options{.path_ = path});
  INFO((connection.has_value() ? std::string_view{} : connection.error().message()));
  REQUIRE(connection.has_value());
  auto applied = st::migrate(*connection);
  INFO((applied.has_value() ? std::string_view{} : applied.error().message()));
  REQUIRE(applied.has_value());
  return std::move(*connection);
}

/** @brief Drive a workflow to `running` and schedule one at-most-once activity for it. */
auto prepare_claim(st::workflow_repository& workflows, st::activity_repository& activities) -> st::activity_claim {
  const auto run_id = record_uuid(0x50);
  REQUIRE(workflows
              .insert_definition(st::workflow_definition{
                  .id_                    = record_uuid(0x40),
                  .name_                  = "durable-evidence-tests",
                  .version_               = 1,
                  .source_                = "return activity.run()\n",
                  .source_sha256_         = std::string(64, 'c'),
                  .lua_version_           = "5.5",
                  .engine_version_        = "1",
                  .capabilities_json_     = "{}",
                  .default_policy_json_   = "{}",
                  .origin_                = st::workflow_origin::builtin,
                  .created_by_session_id_ = std::nullopt,
                  .created_at_            = at(0),
              })
              .has_value());
  REQUIRE(workflows
              .create_run(st::new_workflow_run{
                  .id_                    = run_id,
                  .definition_id_         = record_uuid(0x40),
                  .parent_run_id_         = std::nullopt,
                  .root_run_id_           = std::nullopt,
                  .continued_from_run_id_ = std::nullopt,
                  .history_generation_    = 0,
                  .parent_command_key_    = std::nullopt,
                  .input_json_            = "{}",
                  .policy_snapshot_json_  = "{}",
                  .budget_snapshot_json_  = "{}",
                  .auto_resume_           = true,
                  .event_id_              = record_uuid(0x41),
                  .correlation_id_        = run_id,
                  .started_payload_json_  = "{}",
                  .created_at_            = at(1),
              })
              .has_value());
  const auto advance = [&](st::run_status from, st::run_status to, std::uint64_t sequence, std::uint64_t event) {
    REQUIRE(workflows
                .transition_run(st::run_transition{
                    .run_id_             = run_id,
                    .expected_status_    = from,
                    .expected_sequence_  = sequence,
                    .target_status_      = to,
                    .result_json_        = std::nullopt,
                    .error_json_         = std::nullopt,
                    .event_id_           = record_uuid(event),
                    .event_type_         = "workflow.status_changed",
                    .command_key_        = std::nullopt,
                    .activity_id_        = std::nullopt,
                    .causation_event_id_ = std::nullopt,
                    .correlation_id_     = run_id,
                    .payload_json_       = "{}",
                    .created_at_         = at(2),
                })
                .has_value());
  };
  advance(st::run_status::pending, st::run_status::runnable, 1, 0x42);
  advance(st::run_status::runnable, st::run_status::running, 2, 0x43);

  auto scheduled = activities.schedule(st::schedule_activity_request{
      .id_                         = record_uuid(0x10),
      .run_id_                     = run_id,
      .command_key_                = "command-1",
      .activity_type_              = "acme.spawn",
      .effect_                     = st::activity_effect::at_most_once,
      .idempotency_key_            = std::nullopt,
      .reconciliation_policy_json_ = "{}",
      .late_result_policy_json_    = "{}",
      .input_json_                 = R"json({"value":1})json",
      .input_sha256_               = std::string(64, 'd'),
      .retry_policy_json_          = R"json({"max_attempts":1})json",
      .timeout_at_                 = std::nullopt,
      .expected_run_status_        = st::run_status::running,
      .expected_run_sequence_      = 3,
      .event_id_                   = record_uuid(0x44),
      .correlation_id_             = run_id,
      .event_payload_json_         = R"json({"schema_version":1})json",
      .created_at_                 = at(3),
      .contract_id_                = std::nullopt,
  });
  INFO((scheduled.has_value() ? std::string_view{} : scheduled.error().message()));
  REQUIRE(scheduled.has_value());

  auto claimed =
      activities.claim_next(st::claim_activity_request{.worker_id_        = "spawner",
                                                       .attempt_id_       = record_uuid(0x30),
                                                       .now_              = at(10),
                                                       .lease_expires_at_ = at(100'000),
                                                       .served_ = centurion::engine::store::testing::every_effect("acme.spawn")});
  INFO((claimed.has_value() ? std::string_view{} : claimed.error().message()));
  REQUIRE(claimed.has_value());
  REQUIRE(claimed->has_value());
  return std::move(**claimed);
}

} // namespace

TEST_CASE("an attempt with no admitted intent is the only shape that proves absence", "[extension][evidence][SCN-2674]") {
  const ext::evidence_view empty{record_uuid(0x10), {}};
  CHECK(empty.disposition() == ext::effect_disposition::no_effect_admitted);
  CHECK(empty.empty());

  const auto decision = ext::reconcile(empty);
  CHECK(decision.action_ == ext::reconciliation_action::retry);
  CHECK_FALSE(decision.proven_outcome_.has_value());

  // A documentary intent was never admitted, so it cannot make an effect look started either.
  const ext::evidence_view documentary_only{record_uuid(0x10),
                                            {committed(0x20, record_uuid(0x30), "spawn:build", st::effect_record_kind::intent,
                                                       false, st::effect_record_disposition::documentary, 10)}};
  CHECK(documentary_only.disposition() == ext::effect_disposition::no_effect_admitted);
}

TEST_CASE("committed terminal evidence resolves an attempt and reconciliation accepts it without repeating the effect",
          "[extension][evidence][SCN-2674]") {
  const ext::evidence_view view{record_uuid(0x10),
                                {
                                    admitted_intent(0x20, record_uuid(0x30), 10),
                                    committed(0x21, record_uuid(0x30), "spawn:build/started", st::effect_record_kind::checkpoint,
                                              false, st::effect_record_disposition::admitted, 20, sample_identity()),
                                    committed(0x22, record_uuid(0x30), "spawn:build/exit", st::effect_record_kind::evidence, true,
                                              st::effect_record_disposition::admitted, 30),
                                }};
  CHECK(view.disposition(record_uuid(0x30)) == ext::effect_disposition::resolved);
  CHECK(view.disposition() == ext::effect_disposition::resolved);

  const auto decision = ext::reconcile(view);
  CHECK(decision.action_ == ext::reconciliation_action::accept_completion);
  REQUIRE(decision.proven_outcome_.has_value());
  CHECK(decision.proven_outcome_->operation_key_ == "spawn:build/exit");
  CHECK_FALSE(decision.documentary_only_);

  // Reconciling repeatedly is free of consequence: it is a pure function of committed values.
  CHECK(ext::reconcile(view).proven_outcome_->id_ == decision.proven_outcome_->id_);
  CHECK(view.find(record_uuid(0x30), "spawn:build/started").has_value());
  CHECK_FALSE(view.find(record_uuid(0x30), "never-published").has_value());
}

TEST_CASE("evidence published under an obsolete generation documents the effect without reviving eligibility",
          "[extension][evidence][SCN-2675]") {
  const ext::evidence_view view{record_uuid(0x10),
                                {
                                    admitted_intent(0x20, record_uuid(0x30), 10),
                                    committed(0x21, record_uuid(0x30), "spawn:build/exit", st::effect_record_kind::evidence, true,
                                              st::effect_record_disposition::documentary, 20),
                                }};
  const auto               decision = ext::reconcile(view);
  CHECK(decision.action_ == ext::reconciliation_action::accept_completion);
  CHECK(decision.disposition_ == ext::effect_disposition::resolved);
  // The effect is proven to have happened, and the caller is told the proof arrived on a dead
  // fence, so it must not read the finding as permission to make the run eligible again.
  CHECK(decision.documentary_only_);
  CHECK(decision.detail_.contains("does not restore run eligibility"));
}

TEST_CASE("an activity is classified by its most blocking attempt", "[extension][evidence][SCN-2675]") {
  const ext::evidence_view view{record_uuid(0x10),
                                {
                                    admitted_intent(0x20, record_uuid(0x30), 10),
                                    committed(0x21, record_uuid(0x30), "spawn:build/exit", st::effect_record_kind::evidence, true,
                                              st::effect_record_disposition::admitted, 20),
                                    // A second attempt admitted an intent and then went silent.
                                    admitted_intent(0x22, record_uuid(0x31), 30),
                                }};
  CHECK(view.disposition(record_uuid(0x30)) == ext::effect_disposition::resolved);
  CHECK(view.disposition(record_uuid(0x31)) == ext::effect_disposition::ambiguous_start);
  // The resolved sibling must not mask the unaccounted effect.
  CHECK(view.disposition() == ext::effect_disposition::ambiguous_start);
  CHECK(ext::reconcile(view).action_ == ext::reconciliation_action::await_resolution);
  CHECK(view.attempts() == std::vector<std::string>{record_uuid(0x30), record_uuid(0x31)});
}

TEST_CASE("a crash in the process identity window reports ambiguity rather than absence", "[extension][evidence][SCN-2676]") {
  // The host committed its intent, spawned, and died before recording identity.
  const ext::evidence_view crashed{record_uuid(0x10), {admitted_intent(0x20, record_uuid(0x30), 10)}};
  CHECK(crashed.disposition() == ext::effect_disposition::ambiguous_start);
  const auto decision = ext::reconcile(crashed);
  CHECK(decision.action_ == ext::reconciliation_action::await_resolution);
  CHECK(decision.action_ != ext::reconciliation_action::retry);
  CHECK(crashed.process_claims(record_uuid(0x30)).empty());

  // A checkpoint moves it out of the start window but still proves no outcome.
  const ext::evidence_view checkpointed{
      record_uuid(0x10),
      {
          admitted_intent(0x20, record_uuid(0x30), 10),
          committed(0x21, record_uuid(0x30), "spawn:build/started", st::effect_record_kind::checkpoint, false,
                    st::effect_record_disposition::admitted, 20, sample_identity()),
      }};
  CHECK(checkpointed.disposition() == ext::effect_disposition::unresolved);
  CHECK(ext::reconcile(checkpointed).action_ == ext::reconciliation_action::await_resolution);
  REQUIRE(checkpointed.process_claims(record_uuid(0x30)).size() == 1);
  CHECK(checkpointed.process_claims(record_uuid(0x30)).front().identity_.pid_ == 4242);
}

TEST_CASE("pid reuse does not establish ownership and neither silence proves absence", "[extension][evidence][SCN-2676]") {
  const auto recorded = claim_of();

  // Nothing was recorded: the crash window. Absence of a record is not absence of a process.
  CHECK(ext::classify_process_ownership(std::nullopt, claim_of()) == ext::process_ownership::unknown);
  // Nothing is running at the recorded pid: a process that exited looks exactly like one that
  // never ran, so this is unknown rather than proof that the effect never happened.
  CHECK(ext::classify_process_ownership(recorded, std::nullopt) == ext::process_ownership::unknown);

  // Same pid, different start token: the operating system reused the number.
  CHECK(ext::classify_process_ownership(recorded, claim_of("spawn:build", sample_identity(4242, "boot-9:777777"))) ==
        ext::process_ownership::reused);

  // Same pid and token but a different tree, or a different intended operation, is not ours.
  CHECK(ext::classify_process_ownership(recorded, claim_of("spawn:build", sample_identity(4242, "boot-7:191919", "pgid-1"))) ==
        ext::process_ownership::foreign);
  CHECK(ext::classify_process_ownership(recorded, claim_of("spawn:deploy")) == ext::process_ownership::foreign);
  CHECK(ext::classify_process_ownership(recorded, claim_of("spawn:build", sample_identity(99))) ==
        ext::process_ownership::foreign);

  // Only complete agreement is ownership.
  CHECK(ext::classify_process_ownership(recorded, claim_of()) == ext::process_ownership::owned);
}

TEST_CASE("staging referenced by any record is reported as retained", "[extension][evidence][SCN-2676]") {
  const ext::evidence_view view{record_uuid(0x10),
                                {
                                    admitted_intent(0x20, record_uuid(0x30), 10),
                                    committed(0x21, record_uuid(0x30), "spawn:build/output", st::effect_record_kind::evidence,
                                              true, st::effect_record_disposition::admitted, 20, std::nullopt, "staged-output"),
                                    committed(0x22, record_uuid(0x30), "spawn:build/log", st::effect_record_kind::evidence, false,
                                              st::effect_record_disposition::admitted, 30, std::nullopt, "staged-output"),
                                }};
  CHECK(view.staged_object_keys() == std::vector<std::string>{"staged-output"});
  // The proving record is the earliest terminal one, so a later non-terminal record cannot displace it.
  REQUIRE(view.proven_outcome().has_value());
  CHECK(view.proven_outcome()->operation_key_ == "spawn:build/output");
}

TEST_CASE("records are ordered by publication regardless of the order they are handed over", "[extension][evidence][SCN-2674]") {
  const ext::evidence_view view{record_uuid(0x10),
                                {
                                    committed(0x22, record_uuid(0x30), "spawn:build/exit", st::effect_record_kind::evidence, true,
                                              st::effect_record_disposition::admitted, 30),
                                    admitted_intent(0x20, record_uuid(0x30), 10),
                                    committed(0x21, record_uuid(0x30), "spawn:build/started", st::effect_record_kind::checkpoint,
                                              false, st::effect_record_disposition::admitted, 20, sample_identity()),
                                }};
  REQUIRE(view.records().size() == 3);
  CHECK(view.records()[0].operation_key_ == "spawn:build");
  CHECK(view.records()[1].operation_key_ == "spawn:build/started");
  CHECK(view.records()[2].operation_key_ == "spawn:build/exit");
  CHECK(view.attempt_records(record_uuid(0x30)).size() == 3);
  CHECK(view.attempt_records(record_uuid(0x99)).empty());
}

TEST_CASE("a handler publishes through the fenced publisher and a reconciler accepts the proven outcome exactly once",
          "[extension][evidence][SCN-2674]") {
  evidence_workspace      workspace("publisher");
  auto                    connection = open_migrated(workspace.database_path());
  st::workflow_repository workflows(connection);
  st::activity_repository activities(connection);
  auto                    claimed = prepare_claim(workflows, activities);

  std::uint64_t                                 next = 0x60;
  std::stop_source                              stopping;
  centurion::engine::activity::activity_context context{.claim_ = claimed, .cancellation_ = stopping.get_token()};
  ext::evidence_publisher                       publisher(activities, context, [&next] { return record_uuid(next++); });

  // No effect may start before its intent commits, and a successful publish is the acknowledgement
  // that it did.
  auto intent = publisher.publish_intent("spawn:build", R"json({"argv":["build"]})json", at(20));
  INFO((intent.has_value() ? std::string_view{} : intent.error().message()));
  REQUIRE(intent.has_value());
  CHECK_FALSE(intent->replayed_);
  CHECK(intent->record_.disposition_ == st::effect_record_disposition::admitted);
  // The publisher derives the digest, so a caller cannot publish content its digest does not cover.
  CHECK(intent->record_.content_sha256_ == centurion::engine::crypto::sha256_hex(R"json({"argv":["build"]})json"));

  REQUIRE(publisher
              .publish_process_identity(
                  "spawn:build/started",
                  st::effect_process_identity{.pid_ = 4242, .start_token_ = "boot-7:191919", .process_group_ = "pgid-4242"},
                  R"json({"phase":"started"})json", at(30))
              .has_value());
  REQUIRE(
      publisher.publish_evidence("spawn:build/exit", R"json({"exit_code":0})json", true, "staged-output", at(40)).has_value());
  // Republishing the same operation and content returns the committed record rather than a second one.
  auto repeated = publisher.publish_evidence("spawn:build/exit", R"json({"exit_code":0})json", true, "staged-output", at(999));
  REQUIRE(repeated.has_value());
  CHECK(repeated->replayed_);

  // The reconciler receives values only: `view` owns its records and holds no repository handle.
  auto view = ext::load_evidence(activities, claimed.activity_.id_);
  INFO((view.has_value() ? std::string_view{} : view.error().message()));
  REQUIRE(view.has_value());
  CHECK(view->records().size() == 3);
  CHECK(view->disposition() == ext::effect_disposition::resolved);
  CHECK(view->staged_object_keys() == std::vector<std::string>{"staged-output"});
  REQUIRE(view->process_claims(claimed.attempt_.id_).size() == 1);
  CHECK(ext::classify_process_ownership(
            view->process_claims(claimed.attempt_.id_).front(),
            ext::process_claim{
                .identity_ =
                    st::effect_process_identity{.pid_ = 4242, .start_token_ = "boot-7:191919", .process_group_ = "pgid-4242"},
                .operation_key_ = "spawn:build/started"}) == ext::process_ownership::owned);

  const auto decision = ext::reconcile(*view);
  REQUIRE(decision.action_ == ext::reconciliation_action::accept_completion);
  REQUIRE(decision.proven_outcome_.has_value());

  const auto accept = [&](std::uint64_t event) {
    return activities.complete(st::complete_activity_request{
        .activity_id_        = claimed.activity_.id_,
        .attempt_id_         = claimed.attempt_.id_,
        .worker_id_          = "spawner",
        .lease_generation_   = claimed.attempt_.lease_generation_,
        .result_json_        = decision.proven_outcome_->content_json_,
        .evidence_json_      = "{}",
        .event_id_           = record_uuid(event),
        .correlation_id_     = record_uuid(0x50),
        .event_payload_json_ = "{}",
        .completed_at_       = at(50),
    });
  };
  auto accepted = accept(0x70);
  INFO((accepted.has_value() ? std::string_view{} : accepted.error().message()));
  REQUIRE(accepted.has_value());
  CHECK(accepted->status_ == st::activity_status::completed);

  // Exactly once: terminal acceptance is separately fenced, so a second reconciler reading the same
  // immutable evidence cannot accept the outcome a second time.
  auto second_view = ext::load_evidence(activities, claimed.activity_.id_);
  REQUIRE(second_view.has_value());
  CHECK(ext::reconcile(*second_view).action_ == ext::reconciliation_action::accept_completion);
  CHECK_FALSE(accept(0x71).has_value());
}

// ---------------------------------------------------------------------------------------------
// ADR-0046 -- a documentary record must not mask the admitted proof that follows it.
// ---------------------------------------------------------------------------------------------

TEST_CASE("admitted proof published after a documentary record is the outcome reconciliation acts on",
          "[extension][evidence][SCN-2659]") {
  // The reachable shape for an idempotent activity: attempt one's lease expires and it is retried,
  // attempt one's survivor reports late (documentary), and attempt two proves the outcome under a
  // live fence before its own host dies. Records arrive in publication order, so the documentary
  // record is the first terminal one in the view.
  const ext::evidence_view view{record_uuid(0x10),
                                {
                                    admitted_intent(0x20, record_uuid(0x30), 10),
                                    admitted_intent(0x21, record_uuid(0x31), 20),
                                    committed(0x22, record_uuid(0x30), "spawn:build/exit", st::effect_record_kind::evidence, true,
                                              st::effect_record_disposition::documentary, 30),
                                    committed(0x23, record_uuid(0x31), "spawn:build/exit", st::effect_record_kind::evidence, true,
                                              st::effect_record_disposition::admitted, 40),
                                }};
  CHECK(view.disposition() == ext::effect_disposition::resolved);

  const auto decision = ext::reconcile(view);
  CHECK(decision.action_ == ext::reconciliation_action::accept_completion);
  REQUIRE(decision.proven_outcome_.has_value());

  // Choosing the earlier documentary record would set `documentary_only_`, make the reconciler skip
  // acceptance, and park an activity that durably holds proof the store would have accepted.
  CHECK(decision.proven_outcome_->id_ == record_uuid(0x23));
  CHECK(decision.proven_outcome_->attempt_id_ == record_uuid(0x31));
  CHECK(decision.proven_outcome_->disposition_ == st::effect_record_disposition::admitted);
  CHECK_FALSE(decision.documentary_only_);
}

TEST_CASE("a terminal record belonging to an unresolved attempt never becomes the accepted outcome",
          "[extension][evidence][SCN-2659]") {
  // Only an attempt this view classifies `resolved` can supply the proof, because the durable
  // acceptance path re-queries proof scoped to the attempt named on the request.
  const ext::evidence_view view{record_uuid(0x10),
                                {
                                    committed(0x20, record_uuid(0x30), "spawn:build", st::effect_record_kind::intent, false,
                                              st::effect_record_disposition::documentary, 10),
                                    committed(0x21, record_uuid(0x30), "spawn:build/exit", st::effect_record_kind::evidence, true,
                                              st::effect_record_disposition::admitted, 20),
                                    admitted_intent(0x22, record_uuid(0x31), 30),
                                }};
  // Attempt 0x30 never admitted its intent, so nothing it published proves an admitted effect, and
  // attempt 0x31 admitted one and is still unaccounted for.
  CHECK(view.disposition(record_uuid(0x30)) == ext::effect_disposition::no_effect_admitted);
  CHECK(view.disposition() == ext::effect_disposition::ambiguous_start);
  CHECK_FALSE(view.proven_outcome().has_value());

  const auto decision = ext::reconcile(view);
  CHECK(decision.action_ == ext::reconciliation_action::await_resolution);
  CHECK_FALSE(decision.proven_outcome_.has_value());
}

TEST_CASE("documentary proof is still reported when no admitted record exists", "[extension][evidence][SCN-2659]") {
  const ext::evidence_view view{record_uuid(0x10),
                                {
                                    admitted_intent(0x20, record_uuid(0x30), 10),
                                    committed(0x21, record_uuid(0x30), "spawn:build/exit", st::effect_record_kind::evidence, true,
                                              st::effect_record_disposition::documentary, 20),
                                }};
  const auto               decision = ext::reconcile(view);
  REQUIRE(decision.proven_outcome_.has_value());
  CHECK(decision.proven_outcome_->id_ == record_uuid(0x21));
  CHECK(decision.documentary_only_);
}
