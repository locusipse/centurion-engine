// Verifies slots through a whole runtime: a start gives a project's code for a slot its bundle names, the run keeps a
// copy and passes it to the runs it starts, a call is a recorded step under the calling run's grants, the slot's
// contracts are held on both sides, and a killed process finishes from the copy.
#include <catch2/catch_test_macros.hpp>
#include <csignal>
#include <sqlite3.h>
#include <sys/wait.h>
#include <unistd.h>

import centurion.engine.async;
import centurion.engine.capability;
import centurion.engine.json;
import centurion.engine.runtime;
import centurion.engine.store;
import centurion.engine.workflow;
import std;

#include "manifest_testing.hpp"

namespace {

namespace cap  = centurion::engine::capability;
namespace json = centurion::engine::json;
namespace rt   = centurion::engine::runtime;
namespace st   = centurion::engine::store;
namespace wf   = centurion::engine::workflow;

using std::chrono::milliseconds;

constexpr std::string_view slots = R"([{"name":"check","input":{"required":{"unit":"string"}},)"
                                   R"("output":{"required":{"checks":"array"}}}])";

// Takes the run's own step without code, and calls the slot with it.
constexpr std::string_view ask = R"lua(
if not workflow.has_slot("check") then return workflow.complete([[{"own":true}]]) end
return workflow.complete(workflow.slot("one", "check", [[{"unit":"a"}]]))
)lua";

constexpr std::string_view good = R"lua(return { checks = { "first:" .. input.unit } })lua";

// What a test counts across processes: one line for each real call.
struct journal {
  std::filesystem::path path_;
  bool                  die_{}; ///< Whether `die` kills the process instead of answering.

  auto add(std::string_view line) const -> void {
    std::ofstream(path_, std::ios::app) << line << '\n';
  }
  [[nodiscard]] auto count(std::string_view line) const -> std::size_t {
    std::ifstream input(path_);
    auto          found = std::size_t{0};
    for (std::string read; std::getline(input, read);) {
      found += read == line ? 1U : 0U;
    }
    return found;
  }
};

class counted final : public cap::capability {
  cap::capability_descriptor _descriptor;
  std::shared_ptr<journal>   _journal;

public:
  counted(std::string name, cap::call_default fallback, std::shared_ptr<journal> seen)
      : _descriptor{.name_                 = std::move(name),
                    .version_              = 1,
                    .input_schema_digest_  = "in",
                    .output_schema_digest_ = "out",
                    .limits_schema_digest_ = "limits",
                    .default_              = fallback,
                    .implementation_       = "fake"},
        _journal(std::move(seen)) {
  }
  [[nodiscard]] auto descriptor() const -> cap::capability_descriptor const& override {
    return _descriptor;
  }
  auto call(cap::capability_context, json::value, json::value) -> centurion::engine::async::task<cap::call_outcome> override {
    if (_descriptor.name_ == "slow") {
      std::this_thread::sleep_for(milliseconds{1500}); // Longer than the lease, and than the shortest timeout.
    }
    if (_descriptor.name_.starts_with("die") && _journal->die_) {
      std::raise(SIGKILL); // This process only: no close, no checkpoint.
    }
    _journal->add(_descriptor.name_);
    if (_descriptor.name_ == "garbled") {
      co_return std::unexpected(cap::capability_failure{.code_ = "garbled", .message_ = "no \xff tool", .retryable_ = false});
    }
    co_return cap::capability_result{.value_    = json::document::parse("{}").value(),
                                     .recorded_ = json::document::parse("{}").value()};
  }
};

class workspace {
  std::filesystem::path _path;

public:
  workspace()
      : _path(std::filesystem::temp_directory_path() /
              std::format("centurion-slots-{}-{}", ::getpid(), std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::filesystem::create_directories(_path / "bundles");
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

  auto bundle(std::string_view name, std::string_view main, centurion::engine::testing::manifest_spec spec = {}) const -> void {
    spec.name_ = name;
    if (spec.engine_version_ == "lua-5.5-v12") {
      spec.engine_version_ = "lua-5.5-v13";
    }
    std::filesystem::create_directories(_path / "bundles" / name);
    std::ofstream(_path / "bundles" / name / "bundle.json") << centurion::engine::testing::manifest_text(spec);
    std::ofstream(_path / "bundles" / name / "main.lua") << main;
  }
};

struct engine {
  std::shared_ptr<journal>   seen_;
  std::optional<rt::runtime> host_;
  std::vector<std::string>   asked_{};

  explicit engine(workspace const& space, bool die = false, bool accepts = true)
      : seen_(std::make_shared<journal>(journal{.path_ = space.path() / "calls", .die_ = die})) {
    auto options                = rt::runtime_options{};
    options.database_           = st::options{.path_ = space.path() / "engine.db"};
    options.accepts_slot_code_  = accepts;
    options.lease_duration_     = milliseconds{300};
    options.heartbeat_interval_ = milliseconds{100};
    options.capabilities_       = {std::make_shared<counted>("note", cap::call_default::once, seen_),
                                   std::make_shared<counted>("die.again", cap::call_default::run_again, seen_),
                                   std::make_shared<counted>("die.once", cap::call_default::once, seen_),
                                   std::make_shared<counted>("secret", cap::call_default::run_again, seen_),
                                   std::make_shared<counted>("slow", cap::call_default::run_again, seen_),
                                   std::make_shared<counted>("garbled", cap::call_default::run_again, seen_)};
    auto opened                 = rt::runtime::open(std::move(options));
    INFO((opened ? std::string_view{} : opened.error().message()));
    REQUIRE(opened.has_value());
    host_.emplace(std::move(*opened));
    auto installed = rt::install_bundles(
        host_->bundles(), space.path() / "bundles", [this] { return host_->new_identifier(); }, rt::utc_now());
    INFO((installed ? std::string_view{} : installed.error().message()));
    REQUIRE(installed.has_value());
  }

  // What the next starts set for a parked step; empty leaves it to wait for a person.
  std::optional<milliseconds> park_timeout_{};

  auto begin(std::string name, std::vector<rt::slot_code> code, std::string key = "k")
      -> std::expected<st::workflow_run, rt::error> {
    return rt::start_bundle_run(*host_, rt::bundle_start{.name_        = std::move(name),
                                                         .principal_   = "local",
                                                         .request_key_ = std::move(key),
                                                         .effects_     = {.park_timeout_ = park_timeout_},
                                                         .slots_       = std::move(code)});
  }

  auto start(std::string name, std::vector<rt::slot_code> code, std::string key = "k") -> std::string {
    auto run = begin(std::move(name), std::move(code), std::move(key));
    INFO((run ? std::string_view{} : run.error().message()));
    REQUIRE(run.has_value());
    return run->id_;
  }

  // A drain can return before an attempt's thread has asked for its next call, so this one goes on until no
  // attempt is in flight.
  auto drain() -> void {
    while (true) {
      auto drained = host_->drain();
      INFO((drained ? std::string_view{} : drained.error().message()));
      REQUIRE(drained.has_value());
      if (drained->in_flight_ == 0U) {
        return;
      }
      std::this_thread::sleep_for(milliseconds{1});
    }
  }

  auto read(std::string const& id) -> st::workflow_run {
    auto found = host_->workflows().run(id);
    REQUIRE((found.has_value() && found->has_value()));
    return **found;
  }

  // Runs on the scheduler's thread, which renews the lease of an attempt that takes long, until the run settles.
  auto run_to_the_end(std::string const& id) -> void {
    REQUIRE(host_->start().has_value());
    auto settled = host_->run_until_settled(id, std::chrono::seconds{30});
    REQUIRE(settled.has_value());
    REQUIRE(host_->stop().has_value());
  }

  auto settle(std::string const& id) -> st::workflow_run {
    drain();
    return read(id);
  }

  auto result(std::string const& id) -> std::string {
    auto const run = settle(id);
    INFO(run.error_json_.value_or(""));
    CHECK(run.status_ == st::run_status::completed);
    return rows(std::format("SELECT payload_json FROM workflow_events WHERE run_id = '{}' AND event_type = "
                            "'workflow.completed'",
                            id))
        .at(0);
  }

  auto failure(std::string const& id) -> std::string {
    auto const run = settle(id);
    CHECK(run.status_ == st::run_status::failed);
    return run.error_json_.value_or("");
  }

  auto rows(std::string const& sql) -> std::vector<std::string> {
    sqlite3_stmt* query = nullptr;
    INFO(sql);
    REQUIRE(sqlite3_prepare_v2(host_->database().native_handle(), sql.c_str(), -1, &query, nullptr) == SQLITE_OK);
    auto out = std::vector<std::string>{};
    while (sqlite3_step(query) == SQLITE_ROW) {
      auto const* text = sqlite3_column_text(query, 0);
      out.emplace_back(text ? reinterpret_cast<char const*>(text) : "NULL");
    }
    sqlite3_finalize(query);
    return out;
  }

  auto attempts(std::string const& id) -> std::string {
    return rows(std::format("SELECT count(*) FROM activity_attempts t JOIN activities a ON a.id = t.activity_id "
                            "WHERE a.run_id = '{}'",
                            id))
        .at(0);
  }

  auto child_of(std::string const& id, std::string_view column, std::string_view bundle) -> std::string {
    return rows(std::format("SELECT r.id FROM workflow_runs r JOIN workflow_bundles b ON b.definition_id = r.definition_id "
                            "WHERE r.{} = '{}' AND b.bundle_name = '{}'",
                            column, id, bundle))
        .at(0);
  }

  auto consistent(std::string const& id) -> void {
    auto report = host_->replay(id);
    INFO((report ? std::string_view{report->detail_} : report.error().message()));
    REQUIRE(report.has_value());
    CHECK(report->verdict_ == wf::replay_verdict::consistent);
  }
};

auto check_code(std::string_view source) -> std::vector<rt::slot_code> {
  return {rt::slot_code{.name_ = "check", .source_ = std::string{source}}};
}

auto contains(std::string_view text, std::string_view part) -> bool {
  INFO(text);
  return text.find(part) != std::string_view::npos;
}

// Kills a process that started a run of `build` with @p source while the slot's call is under way, and returns the
// run's ID. The fork is made before any database is open.
auto killed_in_the_call(workspace const& space, std::string_view source, std::optional<milliseconds> park_timeout = {})
    -> std::string {
  auto const report = space.path() / "run-id";
  auto const child  = ::fork();
  REQUIRE(child >= 0);
  if (child == 0) {
    engine host(space, true);
    host.park_timeout_ = park_timeout;
    std::ofstream(report) << host.start("build", check_code(source));
    host.drain();
    ::_exit(1);
  }
  int status = 0;
  REQUIRE(::waitpid(child, &status, 0) == child);
  REQUIRE(WIFSIGNALED(status));
  REQUIRE(WTERMSIG(status) == SIGKILL);
  auto id = std::string{};
  std::ifstream(report) >> id;
  REQUIRE_FALSE(id.empty());
  std::this_thread::sleep_for(milliseconds{600}); // The dead process's lease runs out.
  return id;
}

} // namespace

// Completes with the slot's result, or with the failure it returned.
constexpr std::string_view tried = R"lua(
local got, failed = workflow.try_slot("one", "check", [[{"unit":"a"}]])
return workflow.complete(got or failed)
)lua";

TEST_CASE("a slot runs the code its run was started with, and a run without takes its own step", "[runtime][slot]") {
  workspace space;
  space.bundle("build", ask, {.slots_ = slots});
  engine     host(space);
  auto const with    = host.start("build", check_code(good), "with");
  auto const without = host.start("build", {}, "without");
  CHECK(contains(host.result(with), R"({"checks":["first:a"]})"));
  CHECK(contains(host.result(without), R"({"own":true})"));
  CHECK(host.rows("SELECT count(*) FROM activities") == std::vector<std::string>{"1"});
  CHECK(host.rows("SELECT surface FROM workflow_run_slots") == std::vector<std::string>{"lua-5.5-activity-v1"});
  host.consistent(with);
  host.consistent(without);
}

TEST_CASE("a slot runs the copy after the process was killed, and repeats no finished call", "[runtime][slot]") {
  workspace space;
  space.bundle("build", ask, {.needs_ = R"([{"capability":"die.again"},{"capability":"note"}])", .slots_ = slots});
  auto const id = killed_in_the_call(space, R"lua(
capability.call("note", {})
capability.call("die.again", {})
return { checks = { "copy" } }
)lua");

  engine host(space);
  REQUIRE(host.host_->recover().has_value());
  // The file a project now holds says something else; the same start is not given it.
  auto other = host.begin("build", check_code(good));
  REQUIRE_FALSE(other.has_value());
  CHECK(contains(other.error().message(), "different operation"));
  CHECK(contains(host.result(id), R"({"checks":["copy"]})"));
  CHECK(host.seen_->count("note") == 1U);
  CHECK(host.seen_->count("die.again") == 1U);
  host.consistent(id);
}

TEST_CASE("a command a restart cut off waits for a person, unless the code says it may be repeated", "[runtime][slot]") {
  auto const code = [](std::string_view options) {
    return std::format("capability.call('die.once', {{}}, {})\nreturn {{ checks = json.array({{}}) }}", options);
  };
  SECTION("by default it waits") {
    workspace space;
    space.bundle("build", ask, {.needs_ = R"([{"capability":"die.once"}])", .slots_ = slots});
    auto const id = killed_in_the_call(space, code("{}"));
    engine     host(space);
    REQUIRE(host.host_->recover().has_value());
    host.drain();
    CHECK(host.seen_->count("die.once") == 0U);
    CHECK(host.rows(std::format("SELECT status FROM activities WHERE run_id = '{}'", id)) ==
          std::vector<std::string>{"reconciliation_required"});
    CHECK(host.read(id).status_ != st::run_status::completed);
  }
  SECTION("it waits for try_slot too") {
    workspace space;
    space.bundle("build", tried, {.needs_ = R"([{"capability":"die.once"}])", .slots_ = slots});
    auto const id = killed_in_the_call(space, code("{}"));
    engine     host(space);
    REQUIRE(host.host_->recover().has_value());
    host.drain();
    std::this_thread::sleep_for(milliseconds{100});
    host.drain();
    CHECK(host.rows(std::format("SELECT status FROM activities WHERE run_id = '{}'", id)) ==
          std::vector<std::string>{"reconciliation_required"});
    CHECK(host.read(id).status_ == st::run_status::waiting_activity);
  }
  SECTION("repeated when the code says so") {
    workspace space;
    space.bundle("build", ask, {.needs_ = R"([{"capability":"die.once"}])", .slots_ = slots});
    auto const id = killed_in_the_call(space, code("{ again = true }"));
    engine     host(space);
    REQUIRE(host.host_->recover().has_value());
    CHECK(contains(host.result(id), "checks"));
    CHECK(host.seen_->count("die.once") == 1U);
  }
}

TEST_CASE("a slot's contracts are held on both sides, and a break is not tried again", "[runtime][slot]") {
  struct broken {
    std::string_view main;
    std::string_view source;
    std::string_view code;
    std::string_view says;
  };
  constexpr auto retried = std::string_view{
      R"lua(return workflow.complete(workflow.slot("one", "check", [[{"unit":"a"}]], { retry = { max_attempts = 3, initial_ms = 1 } })))lua"};
  constexpr auto wrong_input = std::string_view{
      R"lua(return workflow.complete(workflow.slot("one", "check", [[{"unit":7}]], { retry = { max_attempts = 3, initial_ms = 1 } })))lua"};
  for (auto const& each : {
           broken{wrong_input, good, "slot_input", "unit"},
           broken{retried, "return { other = 1 }", "slot_result", "checks"},
           broken{retried, "return { checks = 'none' }", "slot_result", "checks"},
           broken{retried, "return 7", "slot_result", "slot check"},
           broken{retried, "local a\nreturn a.argv", "slot_failed", "slot check: "},
           broken{retried, "return (", "slot_failed", "slot check: "},
           broken{retried, "require('util')", "slot_failed", "util"},
           broken{retried, "capability.call('secret', {})\nreturn { checks = json.array({}) }", "capability_not_granted",
                  "secret"},
       }) {
    workspace space;
    space.bundle("build", each.main, {.slots_ = slots});
    engine     host(space);
    auto const id      = host.start("build", check_code(each.source));
    auto const failure = host.failure(id);
    INFO(each.source);
    CHECK(contains(failure, each.code));
    CHECK(contains(failure, each.says));
    CHECK(host.attempts(id) == "1");
    CHECK(host.seen_->count("secret") == 0U);
  }
}

TEST_CASE("the runs a run starts hold its copy, and use it only when their manifest names the slot", "[runtime][slot]") {
  workspace      space;
  constexpr auto children = std::string_view{R"(["named@1","silent@1"])"};
  space.bundle("build", R"lua(
workflow.child("a", "named", "{}")
workflow.child("b", "silent", "{}")
workflow.start("c", "named", "{}")
workflow.complete("{}")
)lua",
               {.children_ = children, .slots_ = slots});
  space.bundle("named", ask, {.slots_ = slots});
  // It names no slot: it takes its own step, and passes the copy on.
  space.bundle("silent", R"lua(
local own = workflow.has_slot("check")
workflow.child("g", "named", "{}")
workflow.complete(own and '{"own":false}' or '{"own":true}')
)lua",
               {.children_ = children});
  engine     host(space);
  auto const root = host.start("build", check_code(good));
  host.result(root);
  auto const named   = host.child_of(root, "parent_run_id", "named");
  auto const silent  = host.child_of(root, "parent_run_id", "silent");
  auto const started = host.child_of(root, "started_by_run_id", "named");
  auto const grand   = host.child_of(silent, "parent_run_id", "named");
  for (auto const& id : {named, started, grand}) {
    CHECK(contains(host.result(id), R"(first:a)"));
    host.consistent(id);
  }
  CHECK(contains(host.result(silent), R"({"own":true})"));
  CHECK(host.rows("SELECT count(*) FROM workflow_run_slots") == std::vector<std::string>{"5"});
}

TEST_CASE("a run whose manifest does not name the slot cannot call it", "[runtime][slot]") {
  workspace space;
  space.bundle("build", "workflow.child('b', 'silent', '{}')\nworkflow.complete('{}')",
               {.children_ = R"(["silent@1"])", .slots_ = slots});
  SECTION("by the call") {
    space.bundle("silent", "workflow.complete(workflow.slot('one', 'check', [[{\"unit\":\"a\"}]]))");
    engine     host(space);
    auto const root = host.start("build", check_code(good));
    CHECK(contains(host.failure(root), "slot_unavailable"));
    CHECK(host.rows("SELECT count(*) FROM activities") == std::vector<std::string>{"0"});
  }
  SECTION("nor by the activity's name, on a surface that does not resolve names") {
    space.bundle("silent",
                 R"lua(workflow.complete(workflow.activity('one', 'slot@1', '{"slot":"check","input":{"unit":"a"}}')))lua",
                 {.engine_version_ = "lua-5.5-v2"});
    engine     host(space);
    auto const root = host.start("build", check_code(good));
    host.drain();
    // The step is scheduled as repeating nothing safely, so the slot's handler never claims it.
    CHECK(host.rows("SELECT count(*) FROM activity_attempts") == std::vector<std::string>{"0"});
    CHECK(host.read(root).status_ != st::run_status::completed);
  }
}

TEST_CASE("a start is refused for code its manifest has no slot for, and on a host that takes none", "[runtime][slot]") {
  workspace space;
  space.bundle("build", ask, {.slots_ = slots});
  engine host(space);
  auto   unknown = host.begin("build", {rt::slot_code{.name_ = "chek", .source_ = "return 1"}}, "unknown");
  REQUIRE_FALSE(unknown.has_value());
  CHECK(contains(unknown.error().message(), "slot_not_named\nbuild@1 has no slot named chek; its slots are: check"));
  auto empty = host.begin("build", check_code(""), "empty");
  REQUIRE_FALSE(empty.has_value());
  CHECK(contains(empty.error().message(), "slot_code_invalid\n"));
  auto huge = host.begin("build", check_code(std::string(64U * 1024U + 1U, ' ')), "huge");
  REQUIRE_FALSE(huge.has_value());
  CHECK(contains(huge.error().message(), "slot_code_invalid\n"));
  auto twice = check_code(good);
  twice.push_back(twice.front());
  auto doubled = host.begin("build", twice, "twice");
  REQUIRE_FALSE(doubled.has_value());
  CHECK(contains(doubled.error().message(), "slot_code_invalid\n"));
  CHECK(host.rows("SELECT count(*) FROM workflow_runs") == std::vector<std::string>{"0"});

  engine closed(space, false, false);
  auto   refused = closed.begin("build", check_code(good), "closed");
  REQUIRE_FALSE(refused.has_value());
  CHECK(contains(refused.error().message(), "slot_not_accepted\n"));
  CHECK(closed.begin("build", {}, "plain").has_value());
}

TEST_CASE("a run's copy is never changed or deleted", "[runtime][slot]") {
  workspace space;
  space.bundle("build", ask, {.slots_ = slots});
  engine host(space);
  host.start("build", check_code(good));
  auto* connection = host.host_->database().native_handle();
  CHECK(sqlite3_exec(connection, "UPDATE workflow_run_slots SET name = 'other'", nullptr, nullptr, nullptr) != SQLITE_OK);
  CHECK(sqlite3_exec(connection, "DELETE FROM workflow_run_slots", nullptr, nullptr, nullptr) != SQLITE_OK);
}

TEST_CASE("migration 16 is not reverted once a run holds a copy of a slot's code", "[runtime][slot][migration]") {
  workspace space;
  space.bundle("build", ask, {.slots_ = slots});
  engine     host(space);
  auto const migrations = st::engine_migrations();
  REQUIRE(migrations.has_value());
  host.start("build", {}, "without");
  REQUIRE(migrations->revert(host.host_->database()).value() == std::optional<std::int64_t>{16});
  REQUIRE(st::migrate(host.host_->database()).value() == 1U);
  host.start("build", check_code(good), "with");
  CHECK_FALSE(migrations->revert(host.host_->database()).has_value());
  CHECK(host.rows("SELECT count(*) FROM workflow_run_slots") == std::vector<std::string>{"1"});
}

TEST_CASE("a host's check sees the code a start gives, also when the held start is admitted", "[runtime][slot]") {
  workspace space;
  space.bundle("build", ask, {.slots_ = slots});
  auto allowed               = std::make_shared<bool>(false);
  auto asked                 = std::make_shared<std::vector<std::string>>();
  auto options               = rt::runtime_options{};
  options.database_          = st::options{.path_ = space.path() / "engine.db"};
  options.accepts_slot_code_ = true;
  options.start_check_ =
      [allowed, asked](rt::start_subject const& subject) -> std::expected<std::optional<rt::start_question>, std::string> {
    for (auto const& code : subject.slots_) {
      asked->push_back(code.name_ + "=" + code.source_);
    }
    if (*allowed) {
      return std::optional<rt::start_question>{};
    }
    return rt::start_question{.prompt_ = "May this code run?"};
  };
  auto host = rt::runtime::open(std::move(options));
  REQUIRE(host.has_value());
  REQUIRE(rt::install_bundles(
              host->bundles(), space.path() / "bundles", [&host] { return host->new_identifier(); }, rt::utc_now())
              .has_value());
  auto run = rt::start_bundle_run(
      *host, rt::bundle_start{.name_ = "build", .principal_ = "local", .request_key_ = "k", .slots_ = check_code(good)});
  REQUIRE(run.has_value());
  *allowed      = true;
  auto admitted = host->settle_start(run->id_, st::start_decision::admit, "local", "yes");
  INFO((admitted ? std::string_view{} : admitted.error().message()));
  REQUIRE(admitted.has_value());
  CHECK(*asked == std::vector<std::string>(2, "check=" + std::string{good}));
}

TEST_CASE("a bundle that can call a slot states both its contracts", "[runtime][slot]") {
  constexpr auto loose = std::string_view{R"([{"name":"check","input":{"unit":"string"},"output":{"checks":"array"}}])"};
  auto const     parse = [](std::string_view version, std::string_view declared) {
    return rt::parse_bundle_manifest(
        centurion::engine::testing::manifest_text({.name_ = "b", .engine_version_ = version, .slots_ = declared}), "", "b");
  };
  auto refused = parse("lua-5.5-v13", loose);
  REQUIRE_FALSE(refused.has_value());
  CHECK(contains(refused.error().message(), "slots[0].input"));
  CHECK(parse("lua-5.5-v13", slots).has_value());
  // A bundle on an earlier surface cannot call a slot, and installs as before.
  CHECK(parse("lua-5.5-v12", loose).has_value());
}

TEST_CASE("try_slot returns a failed step with its code, message and kind, and the run goes on", "[runtime][slot]") {
  struct broken {
    std::string_view source;
    std::string_view code;
    std::string_view kind;
    std::string_view says;
  };
  for (auto const& each : {
           broken{"error('boom')", "slot_failed", "error", "boom"},
           broken{"error({ code = 'no_tool', message = 'missing' })", "no_tool", "error", "missing"},
           broken{"capability.call('secret', {})", "capability_not_granted", "error", "secret"},
           broken{"return (", "slot_failed", "error", "slot check: "},
           broken{"return 7", "slot_result", "contract", "slot check"},
           broken{"while true do end", "resource_exhausted", "limit", "limit"},
       }) {
    INFO(each.source);
    workspace space;
    space.bundle("build", tried, {.slots_ = slots});
    engine     host(space);
    auto const id = host.start("build", check_code(each.source));
    host.run_to_the_end(id);
    auto const got = host.result(id);
    CHECK(contains(got, std::format(R"("code":"{}")", each.code)));
    CHECK(contains(got, std::format(R"("kind":"{}")", each.kind)));
    CHECK(contains(got, each.says));
    CHECK(host.attempts(id) == "1");
    host.consistent(id);
  }
}

TEST_CASE("try_slot returns a result too large for its attempt and a timed out attempt as limits", "[runtime][slot]") {
  workspace space;
  space.bundle("build", tried, {.slots_ = slots});
  space.bundle("timed", R"lua(
local got, failed = workflow.try_slot("one", "check", [[{"unit":"a"}]], { attempt_timeout_ms = 1000 })
return workflow.complete(got or failed)
)lua",
               {.needs_ = R"([{"capability":"slow"}])", .slots_ = slots});
  engine     host(space);
  auto const large = host.start("build", check_code("return { checks = { string.rep('x', 300 * 1024) } }"), "large");
  auto const big   = host.result(large);
  CHECK(contains(big, R"("code":"result_exceeds_reservation")"));
  CHECK(contains(big, R"("kind":"limit")"));
  auto const timed = host.start("timed", check_code("capability.call('slow', {})\nreturn { checks = json.array({}) }"), "timed");
  host.run_to_the_end(timed);
  auto const late = host.result(timed);
  CHECK(contains(late, R"("code":"attempt_timed_out")"));
  CHECK(contains(late, R"("kind":"limit")"));
}

TEST_CASE("try_slot returns a result as slot does, and an input that breaks the contract", "[runtime][slot]") {
  workspace space;
  space.bundle("build", tried, {.slots_ = slots});
  space.bundle("wrong", R"lua(
local got, failed = workflow.try_slot("one", "check", [[{"unit":7}]])
return workflow.complete(got or failed)
)lua",
               {.slots_ = slots});
  engine     host(space);
  auto const fine = host.start("build", check_code(good), "fine");
  CHECK(contains(host.result(fine), R"({"checks":["first:a"]})"));
  auto const wrong = host.start("wrong", check_code(good), "wrong");
  CHECK(contains(host.result(wrong), R"("code":"slot_input")"));
  CHECK(contains(host.result(wrong), R"("kind":"contract")"));
  host.consistent(fine);
  host.consistent(wrong);
}

TEST_CASE("a run goes on past a slot that failed after a restart", "[runtime][slot]") {
  workspace space;
  space.bundle("build", tried, {.needs_ = R"([{"capability":"die.again"},{"capability":"note"}])", .slots_ = slots});
  auto const id = killed_in_the_call(space, R"lua(
capability.call("note", {})
capability.call("die.again", {})
error("after the restart")
)lua");
  engine     host(space);
  REQUIRE(host.host_->recover().has_value());
  auto const got = host.result(id);
  CHECK(contains(got, R"("code":"slot_failed")"));
  CHECK(contains(got, "after the restart"));
  CHECK(host.seen_->count("note") == 1U);
  host.consistent(id);
}

TEST_CASE("try_slot fails the run when the slot can't be called", "[runtime][slot]") {
  workspace space;
  space.bundle("build", "workflow.try_slot('one', 'check', '{}')\nworkflow.complete('{}')", {.slots_ = slots});
  engine     host(space);
  auto const id = host.start("build", {});
  CHECK(contains(host.failure(id), "slot_unavailable"));
}

TEST_CASE("a copy whose source is missing or changed fails the run that calls it", "[runtime][slot]") {
  constexpr auto dropped = std::string_view{
      "PRAGMA foreign_keys=OFF; INSERT OR REPLACE INTO workflow_run_slots SELECT run_id, name, surface, "
      "'0000000000000000000000000000000000000000000000000000000000000000' FROM workflow_run_slots; PRAGMA foreign_keys=ON"};
  constexpr auto changed = std::string_view{
      "DROP TRIGGER lua_module_sources_immutable; UPDATE lua_module_sources SET source = 'return { checks = { 1 } }' "
      "WHERE source_sha256 IN (SELECT source_sha256 FROM workflow_run_slots)"};
  // The run's own step is never taken in the copy's place.
  constexpr auto either = std::string_view{R"lua(
if workflow.has_slot('check') then
  return workflow.complete(workflow.slot('one', 'check', [[{"unit":"a"}]]))
end
workflow.complete('{"own":true}')
)lua"};
  struct fault {
    std::string_view name;
    std::string_view main;
    std::string_view edit;
  };
  for (auto const& each : {fault{"slot, missing", either, dropped}, fault{"try_slot, missing", tried, dropped},
                           fault{"slot, changed", either, changed}, fault{"try_slot, changed", tried, changed}}) {
    INFO(each.name);
    workspace space;
    space.bundle("build", each.main, {.slots_ = slots});
    engine     host(space);
    auto const id = host.start("build", check_code(good));
    REQUIRE(sqlite3_exec(host.host_->database().native_handle(), std::string{each.edit}.c_str(), nullptr, nullptr, nullptr) ==
            SQLITE_OK);
    CHECK(contains(host.failure(id), "slot_code_fault"));
    CHECK(host.rows("SELECT count(*) FROM activities WHERE status = 'completed'") == std::vector<std::string>{"0"});
  }
}

TEST_CASE("a copy that changes after its step is scheduled does not run, and try_slot does not return that", "[runtime][slot]") {
  workspace space;
  space.bundle("build", tried, {.slots_ = slots});
  engine     host(space);
  auto const id = host.start("build", check_code(good));
  REQUIRE(sqlite3_exec(host.host_->database().native_handle(),
                       "DROP TRIGGER lua_module_sources_immutable; CREATE TRIGGER change_the_copy AFTER INSERT ON activities "
                       "BEGIN UPDATE lua_module_sources SET source = 'return { checks = { 1 } }' WHERE source_sha256 IN "
                       "(SELECT source_sha256 FROM workflow_run_slots); END",
                       nullptr, nullptr, nullptr) == SQLITE_OK);
  CHECK(contains(host.failure(id), "slot_code_fault"));
}

TEST_CASE("each child of a group holds the copy, and one that fails leaves the others", "[runtime][slot]") {
  workspace space;
  space.bundle("build", R"lua(
local items = {}
for i, unit in ipairs({ "a", "bad", "c" }) do
  items[i] = { key = unit, input = json.encode({ unit = unit }) }
end
local outcome = workflow.children("units", { workflow = "unit", items = items, on_failure = "collect_all" })
return workflow.complete(json.encode({ succeeded = outcome.succeeded, failed = outcome.failed }))
)lua",
               {.children_ = R"(["unit@1"])", .slots_ = slots});
  space.bundle("unit", R"lua(
local got, failed = workflow.try_slot("one", "check", workflow.input())
return workflow.complete(got or failed)
)lua",
               {.slots_ = slots});
  engine     host(space);
  auto const root = host.start("build", check_code(R"lua(
if input.unit == "bad" then error("this one") end
return { checks = { input.unit } }
)lua"));
  CHECK(contains(host.result(root), R"({"failed":0,"succeeded":3})"));
  auto const children = host.rows(std::format("SELECT id FROM workflow_runs WHERE parent_run_id = '{}'", root));
  REQUIRE(children.size() == 3U);
  auto all = std::string{};
  for (auto const& child : children) {
    all += host.result(child);
    host.consistent(child);
  }
  CHECK(contains(all, R"({"checks":["a"]})"));
  CHECK(contains(all, R"({"checks":["c"]})"));
  CHECK(contains(all, "this one"));
  host.consistent(root);
}

TEST_CASE("an error's text is cut at 4096 bytes, on a whole character", "[runtime][slot]") {
  workspace space;
  space.bundle("build", tried, {.slots_ = slots});
  engine     host(space);
  auto const id  = host.start("build", check_code("error(string.rep('\u{e9}', 3 * 1024 * 1024), 0)"));
  auto const got = host.result(id);
  CHECK(got.size() < 4096U + 512U);
  CHECK(contains(got, " [cut]"));
  CHECK(contains(got, R"("code":"slot_failed")"));
  CHECK(host.rows(std::format("SELECT count(*) FROM activities WHERE run_id = '{}' AND length(error_json) > 4608", id)) ==
        std::vector<std::string>{"0"});
}

TEST_CASE("a slot that runs longer than its lease finishes under the scheduler's thread, in one attempt", "[runtime][slot]") {
  workspace space;
  space.bundle("build", ask, {.needs_ = R"([{"capability":"slow"}])", .slots_ = slots});
  engine     host(space);
  auto const id = host.start("build", check_code("capability.call('slow', {})\nreturn { checks = json.array({}) }"));
  host.run_to_the_end(id);
  CHECK(host.read(id).status_ == st::run_status::completed);
  CHECK(host.attempts(id) == "1");
}

// Runs the slot's code in a process of its own, which must end by itself, then opens the database again: the run has
// failed in the ordinary way, and the next run goes on.
auto fails_and_the_next_goes_on(std::string_view source) -> void {
  workspace space;
  space.bundle("build", "workflow.complete(workflow.slot('one', 'check', [[{\"unit\":\"a\"}]]))", {.slots_ = slots});
  auto const report = space.path() / "run-id";
  auto const child  = ::fork();
  REQUIRE(child >= 0);
  if (child == 0) {
    engine     host(space);
    auto const id = host.start("build", check_code(source), "hostile");
    std::ofstream(report) << id << std::flush;
    host.run_to_the_end(id);
    ::_exit(0);
  }
  int status = 0;
  REQUIRE(::waitpid(child, &status, 0) == child);
  REQUIRE(WIFEXITED(status));
  CHECK(WEXITSTATUS(status) == 0);
  engine host(space);
  REQUIRE(host.host_->recover().has_value());
  auto id = std::string{};
  std::ifstream(report) >> id;
  CHECK(host.read(id).status_ == st::run_status::failed);
  CHECK(host.attempts(id) == "1");
  host.consistent(id);
  auto const next = host.start("build", check_code(good), "next");
  CHECK(contains(host.result(next), R"({"checks":["first:a"]})"));
}

TEST_CASE("an error value that raises when it is read fails the run and no more", "[runtime][slot][hostile]") {
  for (std::string_view const source : {
           R"lua(error(setmetatable({}, { __index = function() error("x") end })))lua",
           R"lua(error(setmetatable({ code = "c" }, { __index = function() error("x") end })))lua",
           R"lua(error(setmetatable({}, { __index = function(t) return t.more end })))lua",
           R"lua(error(setmetatable({}, { __tostring = function() error("x") end, __name = 7, __len = error })))lua",
           R"lua(local t <close> = setmetatable({}, { __close = function()
  error(setmetatable({}, { __index = function() error("x") end }))
end }) error("first"))lua",
       }) {
    INFO(source);
    fails_and_the_next_goes_on(source);
  }
}

TEST_CASE("an error value of any kind fails the run and no more", "[runtime][slot][hostile]") {
  for (std::string_view const source : {
           "error()",
           "error(true)",
           "error(1.5)",
           "error(json.null)",
           "error(error)",
           "error('\\255\\254')",
           "error({ code = '\\255', message = '\\255' })",
           "error({ code = 'a\\0b', message = 'c\\0d' })",
           "local t = {} t.code = t error(t)",
           "error(string.rep('x', 40 * 1024 * 1024))",
       }) {
    INFO(source);
    fails_and_the_next_goes_on(source);
  }
}

TEST_CASE("a limit or a value that cannot be encoded fails the run and no more", "[runtime][slot][hostile]") {
  for (std::string_view const source : {
           "local keep = string.rep('x', 60 * 1024 * 1024) error({ code = 'mine', message = keep })",
           "local keep = {} while true do keep[#keep + 1] = string.rep('x', 1024 * 1024) .. #keep end",
           "local function deeper() local x = deeper() return x end return deeper()",
           "local t = {} t.t = t return { checks = t }",
           "local t = {} for i = 1, 100000 do t = { t } end return { checks = t }",
           "return setmetatable({}, { __index = error, __len = error, __pairs = error })",
           "return { checks = function() end }",
       }) {
    INFO(source);
    fails_and_the_next_goes_on(source);
  }
}

TEST_CASE("try_slot returns a step whose park timed out, recorded, replayed and after a restart", "[runtime][slot]") {
  workspace space;
  // The second step makes the run be evaluated again over the first one's recorded failure.
  space.bundle("build", R"lua(
local first, failed = workflow.try_slot("one", "check", [[{"unit":"a"}]])
local second = workflow.slot("two", "check", [[{"unit":"b"}]])
return workflow.complete(json.encode({ first = first == nil and json.decode(failed) or first, second = json.decode(second) }))
)lua",
               {.needs_ = R"([{"capability":"die.once"}])", .slots_ = slots});
  auto const id = killed_in_the_call(space, R"lua(
if input.unit == "a" then capability.call("die.once", {}) end
return { checks = { input.unit } }
)lua",
                                     milliseconds{200});
  {
    engine host(space);
    REQUIRE(host.host_->recover().has_value());
    host.drain();
    CHECK(host.rows("SELECT status FROM activities") == std::vector<std::string>{"reconciliation_required"});
  }
  std::this_thread::sleep_for(milliseconds{300});
  {
    engine host(space);
    REQUIRE(host.host_->recover().has_value());
    auto const got = host.result(id);
    CHECK(contains(got, R"("code":"effect_outcome_unknown")"));
    CHECK(contains(got, R"("kind":"error")"));
    CHECK(contains(got, "past the park timeout"));
    CHECK(contains(got, R"("checks":["b"])"));
    CHECK(host.seen_->count("die.once") == 0U);
  }
  engine host(space);
  host.consistent(id);
}

TEST_CASE("an error text that is not UTF-8 keeps what it says", "[runtime][slot]") {
  struct garbled {
    std::string_view source;
    std::string_view says;
  };
  for (auto const& each : {
           garbled{R"lua(error("bad \255 byte", 0))lua", "bad \xef\xbf\xbd byte"},
           garbled{R"lua(error({ code = "c\255", message = "cut \226\130 short" }))lua", "cut \xef\xbf\xbd\xef\xbf\xbd short"},
           garbled{R"lua(error({ code = "c\255", message = "m" }))lua", "\"code\":\"c\xef\xbf\xbd\""},
           garbled{R"lua(capability.call("garbled", {}))lua", "no \xef\xbf\xbd tool"},
       }) {
    INFO(each.source);
    workspace space;
    space.bundle("build", tried, {.needs_ = R"([{"capability":"garbled"}])", .slots_ = slots});
    engine     host(space);
    auto const id  = host.start("build", check_code(each.source));
    auto const got = host.result(id);
    CHECK(contains(got, each.says));
    CHECK(contains(got, R"("kind":"error")"));
    host.consistent(id);
  }
}
