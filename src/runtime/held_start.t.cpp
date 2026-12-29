// Verifies a held start through a whole runtime: a host's question holds a root bundle run before its first step,
// only an admission lets it run, and an unanswered, refused or cancelled start never runs.
#include <catch2/catch_test_macros.hpp>
#include <csignal>
#include <sqlite3.h>
#include <sys/wait.h>
#include <unistd.h>

import centurion.engine.capability;
import centurion.engine.crypto;
import centurion.engine.runtime;
import centurion.engine.store;
import centurion.engine.workflow;
import std;

#include "manifest_testing.hpp"

namespace {

namespace rt = centurion::engine::runtime;
namespace st = centurion::engine::store;
namespace wf = centurion::engine::workflow;

using std::chrono::hours;
using std::chrono::milliseconds;
using std::chrono::minutes;

// A bundle whose run asks one question of its own before it ends, so that it can be seen to have run.
constexpr auto script = R"lua(
local answer = workflow.interact("later", [[{"version":1,"prompt":"Go on?","type":"approval"}]])
return workflow.complete("{}")
)lua";

class workspace {
  std::filesystem::path _path;

public:
  workspace()
      : _path(std::filesystem::temp_directory_path() /
              std::format("centurion-held-{}", std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::filesystem::create_directories(_path / "bundles" / "asks");
    std::ofstream(_path / "bundles" / "asks" / "bundle.json")
        << centurion::engine::testing::manifest_text({.name_ = "asks", .needs_ = R"([{"capability":"clock"}])"});
    std::ofstream(_path / "bundles" / "asks" / "main.lua") << script;
  }
  ~workspace() {
    std::error_code ignored;
    std::filesystem::remove_all(_path, ignored);
  }
  workspace(workspace const&)                    = delete;
  auto operator=(workspace const&) -> workspace& = delete;

  [[nodiscard]] auto path() const -> std::filesystem::path const& {
    return _path;
  }
  [[nodiscard]] auto database() const -> std::filesystem::path {
    return _path / "engine.db";
  }
};

// What the host's check answers: a question while the start is not allowed.
struct gate {
  bool                        allowed_{false};
  std::optional<milliseconds> time_limit_{hours{1}};
  std::vector<std::string>    asked_{};
};

auto open(workspace const& space, std::shared_ptr<gate> const& check) -> rt::runtime {
  auto options      = rt::runtime_options{};
  options.database_ = st::options{.path_ = space.database()};
  if (check) {
    options.start_check_ =
        [check](rt::start_subject const& subject) -> std::expected<std::optional<rt::start_question>, std::string> {
      check->asked_.push_back(std::format("{}@{} by {}, {} grant(s)", subject.bundle_name_, subject.bundle_version_,
                                          subject.principal_, subject.grants_.size()));
      if (check->allowed_) {
        return std::optional<rt::start_question>{};
      }
      return rt::start_question{.prompt_ = "May this run start?", .time_limit_ = check->time_limit_};
    };
  }
  auto opened = rt::runtime::open(std::move(options));
  INFO((opened ? std::string_view{} : opened.error().message()));
  REQUIRE(opened.has_value());
  auto installed = rt::install_bundles(
      opened->bundles(), space.path() / "bundles", [&opened] { return opened->new_identifier(); }, rt::utc_now());
  REQUIRE(installed.has_value());
  return std::move(*opened);
}

auto start(rt::runtime& host, std::string key = "k") -> st::workflow_run {
  auto run = rt::start_bundle_run(host, rt::bundle_start{.name_ = "asks", .principal_ = "local", .request_key_ = key});
  INFO((run ? std::string_view{} : run.error().message()));
  REQUIRE(run.has_value());
  return *run;
}

auto read(rt::runtime& host, std::string const& id) -> st::workflow_run {
  auto found = host.workflows().run(id);
  REQUIRE((found.has_value() && found->has_value()));
  return **found;
}

auto rows(rt::runtime& host, std::string const& sql) -> std::vector<std::string> {
  sqlite3_stmt* query = nullptr;
  REQUIRE(sqlite3_prepare_v2(host.database().native_handle(), sql.c_str(), -1, &query, nullptr) == SQLITE_OK);
  auto out = std::vector<std::string>{};
  while (sqlite3_step(query) == SQLITE_ROW) {
    auto const* text = sqlite3_column_text(query, 0);
    out.emplace_back(text ? reinterpret_cast<char const*>(text) : "");
  }
  sqlite3_finalize(query);
  return out;
}

auto events(rt::runtime& host, std::string const& run_id) -> std::vector<std::string> {
  return rows(host, std::format("SELECT event_type FROM workflow_events WHERE run_id = '{}' ORDER BY sequence", run_id));
}

// Nothing of the workflow ran: no evaluation was claimed, and nothing was scheduled.
auto never_ran(rt::runtime& host, std::string const& run_id) -> bool {
  auto const history = events(host, run_id);
  return rows(host, std::format("SELECT count(*) FROM activities WHERE run_id = '{}'", run_id)) ==
             std::vector<std::string>{"0"} &&
         rows(host, std::format("SELECT count(*) FROM interactions WHERE run_id = '{}' AND command_key <> 'start.grants'",
                                run_id)) == std::vector<std::string>{"0"} &&
         !std::ranges::contains(history, "workflow.running") && !std::ranges::contains(history, "workflow.status_changed");
}

auto drain_at(rt::runtime& host, st::timestamp at) -> void {
  auto drained = host.drain([at] { return at; });
  INFO((drained ? std::string_view{} : drained.error().message()));
  REQUIRE(drained.has_value());
}

auto replayed(rt::runtime& host, std::string const& run_id) -> wf::replay_report {
  auto report = host.replay(run_id);
  REQUIRE(report.has_value());
  INFO(report->detail_);
  CHECK(report->verdict_ == wf::replay_verdict::consistent);
  return *report;
}

auto question(rt::runtime& host, std::string const& run_id) -> st::interaction {
  auto hold = host.workflows().start_hold_of(run_id);
  REQUIRE((hold.has_value() && hold->has_value()));
  auto found = host.interactions().get((**hold).interaction_id_);
  REQUIRE((found.has_value() && found->has_value()));
  return **found;
}

auto state_of(rt::runtime& host, std::string const& run_id) -> st::start_hold_state {
  auto hold = host.workflows().start_hold_of(run_id);
  REQUIRE((hold.has_value() && hold->has_value()));
  return (**hold).state_;
}

// The store's answer, so that a test can say when it was given.
auto answer(rt::runtime& host, std::string const& run_id, std::optional<st::start_decision> decision, st::timestamp at,
            std::string key, std::string response = R"("approve")") -> std::expected<st::interaction_answer_result, st::error> {
  auto const asked = question(host, run_id);
  return host.interactions().answer(st::interaction_answer_request{
      .lineage_ref_           = std::nullopt,
      .interaction_id_        = asked.id_,
      .response_json_         = response,
      .response_sha256_       = centurion::engine::crypto::sha256_hex(response),
      .expected_run_sequence_ = std::nullopt,
      .event_id_              = host.new_identifier(),
      .correlation_id_        = asked.id_,
      .answered_at_           = at,
      .request_               = st::request_identity{.scope_ = "local", .key_ = key, .operation_digest_ = std::string(64, 'a')},
      .start_decision_        = decision,
      .failed_event_id_       = host.new_identifier(),
  });
}

auto control(rt::runtime& host, st::run_control_operation operation, std::string const& run_id) -> void {
  auto result = host.controls().control(st::run_control_request{
      .operation_               = operation,
      .lineage_ref_             = std::nullopt,
      .run_id_                  = run_id,
      .expected_event_sequence_ = read(host, run_id).last_event_sequence_,
      .correlation_id_          = run_id,
      .reason_                  = "test",
      .requested_at_            = rt::utc_now(),
      .request_ =
          st::request_identity{.scope_ = "local", .key_ = host.new_identifier(), .operation_digest_ = std::string(64, 'c')},
      .event_factory_ = [&host](std::string_view, std::string_view event_type, std::optional<std::string_view>,
                                std::uint64_t generation,
                                std::uint64_t) -> std::expected<st::run_control_event_values, st::error> {
        return st::run_control_event_values{
            .id_           = host.new_identifier(),
            .payload_json_ = std::format(R"json({{"schema_version":1,"control_generation":{},"event_type":"{}"}})json",
                                         generation, event_type)};
      },
  });
  INFO((result ? std::string_view{} : result.error().message()));
  REQUIRE(result.has_value());
}

} // namespace

TEST_CASE("a held start that nobody answers fails and never runs", "[runtime][held]") {
  workspace  space;
  auto       check = std::make_shared<gate>();
  auto       host  = open(space, check);
  auto const run   = start(host);
  CHECK(run.status_ == st::run_status::waiting_user);
  CHECK(check->asked_ == std::vector<std::string>{"asks@1 by local, 1 grant(s)"});
  auto const asked = question(host, run.id_);
  CHECK(asked.prompt_ == "May this run start?");
  REQUIRE(asked.expires_at_.has_value());

  // Nothing moves before the limit, however often the scheduler passes.
  drain_at(host, *asked.expires_at_ - milliseconds{1});
  CHECK(read(host, run.id_).status_ == st::run_status::waiting_user);

  drain_at(host, *asked.expires_at_);
  drain_at(host, *asked.expires_at_ + hours{1});
  auto const ended = read(host, run.id_);
  CHECK(ended.status_ == st::run_status::failed);
  CHECK(ended.error_json_ ==
        R"({"code":"grant_unanswered","message":"nobody answered what the start of asks@1 asked for within 1 h; )"
        R"(nothing was granted","retryable":false})");
  CHECK(state_of(host, run.id_) == st::start_hold_state::expired);
  CHECK(never_ran(host, run.id_));
  CHECK(events(host, run.id_) ==
        std::vector<std::string>{"workflow.started", "interaction.requested", "interaction.expired", "workflow.failed"});
  // Too late to admit it, even once the host would no longer ask.
  check->allowed_ = true;
  auto late       = host.settle_start(run.id_, st::start_decision::admit, "local");
  CHECK_FALSE(late.has_value());
  CHECK(read(host, run.id_).status_ == st::run_status::failed);
  CHECK(replayed(host, run.id_).commands_ == 0U);
}

TEST_CASE("an answer after the limit admits nothing, before any pass has ended the run", "[runtime][held]") {
  workspace  space;
  auto       check = std::make_shared<gate>();
  auto       host  = open(space, check);
  auto const run   = start(host);
  auto const asked = question(host, run.id_);
  auto const late  = answer(host, run.id_, st::start_decision::admit, *asked.expires_at_, "late");
  REQUIRE_FALSE(late.has_value());
  CHECK(late.error().message().starts_with("grant_unanswered\n"));
  CHECK(read(host, run.id_).status_ == st::run_status::waiting_user);
  drain_at(host, *asked.expires_at_);
  CHECK(read(host, run.id_).status_ == st::run_status::failed);
  CHECK(never_ran(host, run.id_));
}

TEST_CASE("a held start waits across a restart, and runs to its end once admitted", "[runtime][held]") {
  workspace   space;
  auto        check = std::make_shared<gate>();
  std::string id;
  {
    auto host = open(space, check);
    id        = start(host).id_;
  }
  auto host = open(space, check);
  REQUIRE(host.recover().has_value());
  drain_at(host, rt::utc_now());
  CHECK(read(host, id).status_ == st::run_status::waiting_user);
  CHECK(never_ran(host, id));

  check->allowed_ = true;
  auto admitted   = host.settle_start(id, st::start_decision::admit, "local", "yes");
  INFO((admitted ? std::string_view{} : admitted.error().message()));
  REQUIRE(admitted.has_value());
  CHECK(admitted->status_ == st::run_status::pending);
  CHECK(check->asked_.back() == "asks@1 by local, 1 grant(s)");
  drain_at(host, rt::utc_now());
  CHECK(read(host, id).status_ == st::run_status::waiting_user); // The workflow's own question now.

  // The same decision under the same key is the same answer.
  auto again = host.settle_start(id, st::start_decision::admit, "local", "yes");
  REQUIRE(again.has_value());
  CHECK(rows(host, "SELECT count(*) FROM workflow_events WHERE event_type = 'interaction.answered'") ==
        std::vector<std::string>{"1"});

  auto const own = rows(host, std::format("SELECT id FROM interactions WHERE run_id = '{}' AND command_key = 'later'", id));
  REQUIRE(own.size() == 1U);
  auto const response = std::string{R"("approve")"};
  REQUIRE(host.interactions()
              .answer(st::interaction_answer_request{
                  .lineage_ref_           = std::nullopt,
                  .interaction_id_        = own.front(),
                  .response_json_         = response,
                  .response_sha256_       = centurion::engine::crypto::sha256_hex(response),
                  .expected_run_sequence_ = std::nullopt,
                  .event_id_              = host.new_identifier(),
                  .correlation_id_        = own.front(),
                  .answered_at_           = rt::utc_now(),
                  .request_ = st::request_identity{.scope_ = "local", .key_ = "go", .operation_digest_ = std::string(64, 'b')},
              })
              .has_value());
  drain_at(host, rt::utc_now());
  CHECK(read(host, id).status_ == st::run_status::completed);
  CHECK(replayed(host, id).commands_ == 1U);
}

TEST_CASE("a held start survives the process that held it being killed", "[runtime][held]") {
  workspace  space;
  auto const report = space.path() / "run-id";
  auto const child  = ::fork();
  REQUIRE(child >= 0);
  if (child == 0) {
    auto check = std::make_shared<gate>();
    auto host  = open(space, check);
    std::ofstream(report) << start(host).id_;
    std::raise(SIGKILL); // This process only: no close, no checkpoint.
    ::_exit(1);
  }
  int status = 0;
  REQUIRE(::waitpid(child, &status, 0) == child);
  REQUIRE(WIFSIGNALED(status));
  REQUIRE(WTERMSIG(status) == SIGKILL);
  auto id = std::string{};
  std::ifstream(report) >> id;
  REQUIRE_FALSE(id.empty());

  auto check = std::make_shared<gate>();
  auto host  = open(space, check);
  REQUIRE(host.recover().has_value());
  drain_at(host, rt::utc_now());
  CHECK(read(host, id).status_ == st::run_status::waiting_user);
  CHECK(state_of(host, id) == st::start_hold_state::held);
  CHECK(never_ran(host, id));
  drain_at(host, *question(host, id).expires_at_);
  CHECK(read(host, id).status_ == st::run_status::failed);
  CHECK(never_ran(host, id));
}

TEST_CASE("a held start is admitted only when the host no longer asks", "[runtime][held]") {
  workspace  space;
  auto       check = std::make_shared<gate>();
  auto       host  = open(space, check);
  auto const run   = start(host);

  auto still = host.settle_start(run.id_, st::start_decision::admit, "local");
  REQUIRE_FALSE(still.has_value());
  CHECK(still.error().message().starts_with("still_held\n"));
  auto stranger = host.settle_start(run.id_, st::start_decision::refuse, "someone");
  REQUIRE_FALSE(stranger.has_value());
  CHECK(stranger.error().code() == rt::error_code::not_found);
  CHECK(read(host, run.id_).status_ == st::run_status::waiting_user);
  CHECK(state_of(host, run.id_) == st::start_hold_state::held);

  // A process without a check cannot know that the start is allowed, so it admits none.
  auto other = open(space, nullptr);
  auto blind = other.settle_start(run.id_, st::start_decision::admit, "local");
  REQUIRE_FALSE(blind.has_value());
  CHECK(blind.error().message().starts_with("still_held\n"));
  CHECK(state_of(host, run.id_) == st::start_hold_state::held);
  CHECK(never_ran(host, run.id_));
}

TEST_CASE("a refused start fails without running, and the refusal is repeated on its key", "[runtime][held]") {
  workspace  space;
  auto       check   = std::make_shared<gate>();
  auto       host    = open(space, check);
  auto const run     = start(host);
  auto       refused = host.settle_start(run.id_, st::start_decision::refuse, "local", "no");
  INFO((refused ? std::string_view{} : refused.error().message()));
  REQUIRE(refused.has_value());
  CHECK(refused->status_ == st::run_status::failed);
  CHECK(refused->error_json_ ==
        R"({"code":"grant_refused","message":"the start of asks@1 was refused; nothing was granted","retryable":false})");
  CHECK(state_of(host, run.id_) == st::start_hold_state::refused);
  REQUIRE(host.settle_start(run.id_, st::start_decision::refuse, "local", "no").has_value());
  check->allowed_ = true;
  CHECK_FALSE(host.settle_start(run.id_, st::start_decision::admit, "local", "yes").has_value());
  drain_at(host, rt::utc_now());
  CHECK(never_ran(host, run.id_));
  CHECK(replayed(host, run.id_).commands_ == 0U);
}

TEST_CASE("an ordinary answer does not settle a held start, nor does a change to the run's status", "[runtime][held]") {
  workspace  space;
  auto       check = std::make_shared<gate>();
  auto       host  = open(space, check);
  auto const run   = start(host);
  auto const plain = answer(host, run.id_, std::nullopt, rt::utc_now(), "plain");
  REQUIRE_FALSE(plain.has_value());
  CHECK(plain.error().message() ==
        "held_start\nthis question is about a run's start: the host that asked settles it, or cancel the run");
  auto const mismatched = answer(host, run.id_, st::start_decision::admit, rt::utc_now(), "mixed", R"("reject")");
  CHECK_FALSE(mismatched.has_value());

  // The database itself refuses, whatever writes to it.
  for (auto const* status : {"pending", "runnable", "running", "completed"}) {
    INFO(status);
    CHECK(sqlite3_exec(host.database().native_handle(),
                       std::format("UPDATE workflow_runs SET status = '{}' WHERE id = '{}'", status, run.id_).c_str(), nullptr,
                       nullptr, nullptr) != SQLITE_OK);
  }
  CHECK(sqlite3_exec(host.database().native_handle(),
                     std::format("UPDATE interactions SET status = 'answered', response_json = '\"approve\"', "
                                 "response_sha256 = '{}', terminal_event_sequence = 3, resolved_at = 1 WHERE run_id = '{}'",
                                 std::string(64, 'a'), run.id_)
                         .c_str(),
                     nullptr, nullptr, nullptr) != SQLITE_OK);
  CHECK(read(host, run.id_).status_ == st::run_status::waiting_user);
  drain_at(host, rt::utc_now());
  CHECK(never_ran(host, run.id_));
}

TEST_CASE("a held start can be cancelled, and paused until its limit", "[runtime][held][control]") {
  workspace space;
  auto      check = std::make_shared<gate>();
  auto      host  = open(space, check);

  auto const cancelled = start(host, "cancelled");
  control(host, st::run_control_operation::cancel, cancelled.id_);
  CHECK(read(host, cancelled.id_).status_ == st::run_status::cancelled);
  CHECK(state_of(host, cancelled.id_) == st::start_hold_state::cancelled);
  check->allowed_ = true;
  CHECK_FALSE(host.settle_start(cancelled.id_, st::start_decision::admit, "local").has_value());
  check->allowed_ = false;
  CHECK(never_ran(host, cancelled.id_));
  CHECK(replayed(host, cancelled.id_).commands_ == 0U);

  auto const resumed = start(host, "resumed");
  control(host, st::run_control_operation::pause, resumed.id_);
  // A pause takes effect at the next pass; until then it already bars a decision.
  CHECK_FALSE(host.settle_start(resumed.id_, st::start_decision::refuse, "local").has_value());
  drain_at(host, rt::utc_now());
  CHECK(read(host, resumed.id_).status_ == st::run_status::paused);
  CHECK_FALSE(host.settle_start(resumed.id_, st::start_decision::refuse, "local").has_value());
  control(host, st::run_control_operation::resume, resumed.id_);
  CHECK(read(host, resumed.id_).status_ == st::run_status::waiting_user);
  CHECK(state_of(host, resumed.id_) == st::start_hold_state::held);

  auto const paused = start(host, "paused");
  control(host, st::run_control_operation::pause, paused.id_);
  drain_at(host, rt::utc_now());
  CHECK(read(host, paused.id_).status_ == st::run_status::paused);
  drain_at(host, *question(host, paused.id_).expires_at_);
  CHECK(read(host, paused.id_).status_ == st::run_status::failed);
  CHECK(state_of(host, paused.id_) == st::start_hold_state::expired);
  CHECK(never_ran(host, paused.id_));

  // Past its limit, a cancelled start stays cancelled.
  drain_at(host, rt::utc_now() + hours{48});
  CHECK(read(host, cancelled.id_).status_ == st::run_status::cancelled);
}

TEST_CASE("the time a start is held is not the run's", "[runtime][held]") {
  workspace space;
  auto      check     = std::make_shared<gate>();
  check->time_limit_  = std::nullopt; // As long as the run's deadline.
  auto       host     = open(space, check);
  auto const run      = start(host);
  auto const asked    = question(host, run.id_);
  auto const deadline = [&] {
    return std::stoll(
        rows(host, std::format("SELECT run_deadline_at FROM run_resource_budgets WHERE run_id = '{}'", run.id_)).front());
  };
  auto const before = deadline();
  REQUIRE(asked.expires_at_.has_value());
  CHECK(asked.expires_at_->time_since_epoch() == milliseconds{before});

  auto const admitted = answer(host, run.id_, st::start_decision::admit, asked.requested_at_ + minutes{20}, "later");
  INFO((admitted ? std::string_view{} : admitted.error().message()));
  REQUIRE(admitted.has_value());
  CHECK(deadline() - before == milliseconds{minutes{20}}.count());
}

TEST_CASE("a repeated start request returns its held run", "[runtime][held]") {
  workspace  space;
  auto       check = std::make_shared<gate>();
  auto       host  = open(space, check);
  auto const first = start(host, "same");
  auto const again = start(host, "same");
  CHECK(again.id_ == first.id_);
  CHECK(again.status_ == st::run_status::waiting_user);
  CHECK(rows(host, "SELECT count(*) FROM interactions") == std::vector<std::string>{"1"});
}

TEST_CASE("a start the check allows or refuses is not held", "[runtime][held]") {
  workspace space;
  auto      check = std::make_shared<gate>();
  check->allowed_ = true;
  auto       host = open(space, check);
  auto const run  = start(host, "allowed");
  CHECK(run.status_ == st::run_status::pending);
  CHECK(rows(host, "SELECT count(*) FROM workflow_run_holds") == std::vector<std::string>{"0"});
  auto none = host.settle_start(run.id_, st::start_decision::admit, "local");
  REQUIRE_FALSE(none.has_value());
  CHECK(none.error().message().starts_with("not_held\n"));

  auto options         = rt::runtime_options{};
  options.database_    = st::options{.path_ = space.database()};
  options.start_check_ = [](rt::start_subject const&) -> std::expected<std::optional<rt::start_question>, std::string> {
    return std::unexpected("the list cannot be read");
  };
  auto broken = rt::runtime::open(std::move(options));
  REQUIRE(broken.has_value());
  auto refused = rt::start_bundle_run(*broken, rt::bundle_start{.name_ = "asks", .principal_ = "local", .request_key_ = "x"});
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error().message() == "grant_refused\nthe list cannot be read");
  CHECK(rows(host, "SELECT count(*) FROM workflow_runs") == std::vector<std::string>{"1"});
}

TEST_CASE("a workflow cannot ask a question under the held start's key", "[runtime][held]") {
  workspace space;
  auto      host = open(space, nullptr);
  auto      run  = rt::start_script_run(
      host,
      rt::script_start{.source_ = R"lua(workflow.interact("start.grants", [[{"version":1,"prompt":"?","type":"approval"}]]))lua",
                       .name_   = "reserved",
                       .principal_ = "local"});
  REQUIRE(run.has_value());
  drain_at(host, rt::utc_now());
  auto const ended = read(host, run->id_);
  CHECK(ended.status_ == st::run_status::failed);
  CHECK(rows(host, "SELECT count(*) FROM interactions") == std::vector<std::string>{"0"});
}

TEST_CASE("migration 15 keeps the runs of a database of version 14, and is not reverted under a held start",
          "[runtime][held][migration]") {
  workspace space;
  auto      check       = std::make_shared<gate>();
  check->allowed_       = true;
  auto       host       = open(space, check);
  auto const migrations = st::engine_migrations();
  REQUIRE(migrations.has_value());

  auto const finished = start(host, "finished");
  auto const open_run = start(host, "open");
  drain_at(host, rt::utc_now()); // Both ask their own question.
  control(host, st::run_control_operation::cancel, finished.id_);
  REQUIRE(migrations->revert(host.database()).value() == std::optional<std::int64_t>{16});
  REQUIRE(migrations->revert(host.database()).value() == std::optional<std::int64_t>{15});
  REQUIRE(st::migrate(host.database()).value() == 2U);
  CHECK(read(host, finished.id_).status_ == st::run_status::cancelled);
  CHECK(read(host, open_run.id_).status_ == st::run_status::waiting_user);

  check->allowed_ = false;
  auto const held = start(host, "held");
  REQUIRE(migrations->revert(host.database()).value() == std::optional<std::int64_t>{16});
  CHECK_FALSE(migrations->revert(host.database()).has_value());
  CHECK(state_of(host, held.id_) == st::start_hold_state::held);
  REQUIRE(st::migrate(host.database()).value() == 1U); // 0016 went before 0015 was refused.
  control(host, st::run_control_operation::cancel, held.id_);
  REQUIRE(migrations->revert(host.database()).value() == std::optional<std::int64_t>{16});
  REQUIRE(migrations->revert(host.database()).value() == std::optional<std::int64_t>{15});
}

TEST_CASE("a held start is not admitted once its bundle is retired", "[runtime][held]") {
  workspace  space;
  auto       check = std::make_shared<gate>();
  auto       host  = open(space, check);
  auto const run   = start(host);
  REQUIRE(host.bundles().retire("asks", 1, rt::utc_now()).has_value());
  check->allowed_    = true;
  auto const refused = host.settle_start(run.id_, st::start_decision::admit, "local");
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error().message() == "still_held\nthe bundle asks@1 was retired; refuse the start or cancel the run");
  CHECK(state_of(host, run.id_) == st::start_hold_state::held);
  CHECK(never_ran(host, run.id_));
  REQUIRE(host.settle_start(run.id_, st::start_decision::refuse, "local").has_value());
  CHECK(read(host, run.id_).status_ == st::run_status::failed);
}

TEST_CASE("a held start is admitted only if the grant policy still allows it", "[runtime][held]") {
  workspace  space;
  auto       check = std::make_shared<gate>();
  auto       host  = open(space, check);
  auto const run   = start(host);

  auto judged          = std::make_shared<std::vector<std::string>>();
  auto options         = rt::runtime_options{};
  options.database_    = st::options{.path_ = space.database()};
  options.start_check_ = [](rt::start_subject const&) -> std::expected<std::optional<rt::start_question>, std::string> {
    return std::optional<rt::start_question>{};
  };
  options.grant_policy_ = [judged](std::string_view                      principal,
                                   std::span<const st::capability_grant> grants) -> std::expected<void, std::string> {
    judged->push_back(std::format("{} {}", principal, grants.front().capability_));
    return std::unexpected("no clocks any more");
  };
  auto strict = rt::runtime::open(std::move(options));
  REQUIRE(strict.has_value());
  auto const refused = strict->settle_start(run.id_, st::start_decision::admit, "local");
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error().message() == "still_held\nno clocks any more");
  CHECK(*judged == std::vector<std::string>{"local clock"});
  CHECK(state_of(host, run.id_) == st::start_hold_state::held);
  CHECK(never_ran(host, run.id_));
}

TEST_CASE("of two decisions taken at once, the start leaves its hold once", "[runtime][held][race]") {
  workspace space;
  // Each side has its own connection and its own check, as two processes would.
  auto allow = [] {
    auto check      = std::make_shared<gate>();
    check->allowed_ = true;
    return check;
  };
  auto holding = std::make_shared<gate>();
  auto host    = open(space, holding);
  auto first   = open(space, allow());
  auto second  = open(space, allow());

  using pair = std::pair<st::start_decision, st::start_decision>;
  auto round = 0;
  for (auto const& [left, right] :
       {pair{st::start_decision::admit, st::start_decision::refuse}, pair{st::start_decision::admit, st::start_decision::admit},
        pair{st::start_decision::refuse, st::start_decision::refuse}}) {
    for (auto index = 0; index < 8; ++index) {
      auto const run  = start(host, std::format("round-{}", ++round));
      auto       gate = std::barrier{2};
      auto       won  = std::array<bool, 2>{};
      {
        auto const settle = [&](rt::runtime& side, st::start_decision decision, std::size_t slot) {
          gate.arrive_and_wait();
          won[slot] = side.settle_start(run.id_, decision, "local").has_value();
        };
        auto one = std::jthread{settle, std::ref(first), left, 0U};
        auto two = std::jthread{settle, std::ref(second), right, 1U};
      }
      INFO("round " << round);
      auto const state = state_of(host, run.id_);
      auto const ended = read(host, run.id_).status_;
      CHECK((state == st::start_hold_state::admitted
                 ? ended == st::run_status::pending
                 : state == st::start_hold_state::refused && ended == st::run_status::failed));
      CHECK((won[0] || won[1]));
      if (left != right) {
        CHECK(won[0] != won[1]);
        CHECK(won[state == st::start_hold_state::admitted ? 0 : 1]);
      }
      CHECK(rows(host, std::format("SELECT count(*) FROM workflow_events WHERE run_id = '{}' AND event_type = "
                                   "'interaction.answered'",
                                   run.id_)) == std::vector<std::string>{"1"});
    }
  }
}
