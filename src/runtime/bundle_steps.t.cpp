// A bundle's own Lua step through a whole runtime: the manifest names which of its files are activities, a workflow
// calls one by that name, the step runs over the run's grants with the limits of a Lua activity, and a host has to
// say that it runs them.
#include <catch2/catch_test_macros.hpp>
#include <sqlite3.h>

import centurion.engine.activity;
import centurion.engine.async;
import centurion.engine.capability;
import centurion.engine.json;
import centurion.engine.lua;
import centurion.engine.runtime;
import centurion.engine.scheduler;
import centurion.engine.store;
import centurion.engine.workflow;
import std;

#include "manifest_testing.hpp"

namespace {

namespace cap      = centurion::engine::capability;
namespace json     = centurion::engine::json;
namespace rt       = centurion::engine::runtime;
namespace st       = centurion::engine::store;
namespace workflow = centurion::engine::workflow;

// What the toy capability was asked, by which activity.
struct seen {
  std::atomic_int          calls_{};
  std::mutex               mutex_;
  std::vector<std::string> activities_;
};

// `count` (run again): `{"n": k}` for the k-th real call. With `{"fail": true}`, the second call fails, retryable;
// with `{"hang": true}`, it waits until its attempt is stopped.
class counter final : public cap::capability {
  cap::capability_descriptor _descriptor{.name_                 = "count",
                                         .version_              = 1,
                                         .input_schema_digest_  = "in",
                                         .output_schema_digest_ = "out",
                                         .limits_schema_digest_ = "limits",
                                         .default_              = cap::call_default::run_again,
                                         .implementation_       = "fake"};
  std::shared_ptr<seen>      _seen;

public:
  explicit counter(std::shared_ptr<seen> record) : _seen(std::move(record)) {
  }
  [[nodiscard]] auto descriptor() const -> cap::capability_descriptor const& override {
    return _descriptor;
  }
  auto call(cap::capability_context context, json::value input, json::value)
      -> centurion::engine::async::task<cap::call_outcome> override {
    auto const n = ++_seen->calls_;
    {
      std::scoped_lock lock(_seen->mutex_);
      _seen->activities_.push_back(context.activity_type_);
    }
    if (input.at_key("hang") && n == 2) {
      while (!context.cancellation_.stop_requested()) {
        std::this_thread::sleep_for(std::chrono::milliseconds{5});
      }
      co_return std::unexpected(cap::capability_failure{.code_ = "stopped", .message_ = "stopped", .retryable_ = true});
    }
    if (input.at_key("fail") && n == 2) {
      co_return std::unexpected(cap::capability_failure{.code_ = "busy", .message_ = "try again", .retryable_ = true});
    }
    auto const text = std::format(R"({{"n":{}}})", n);
    co_return cap::capability_result{.value_    = json::document::parse(text).value(),
                                     .recorded_ = json::document::parse(text).value()};
  }
};

class workspace {
  std::filesystem::path _path;

public:
  workspace()
      : _path(std::filesystem::temp_directory_path() /
              std::format("centurion-steps-{}", std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::filesystem::create_directories(_path);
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
  auto write(std::filesystem::path const& relative, std::string_view text) const -> void {
    std::filesystem::create_directories((_path / relative).parent_path());
    std::ofstream(_path / relative, std::ios::binary) << text;
  }
};

constexpr auto rank_step = std::string_view{R"([{"name":"rank","module":"steps.rank","surface":"lua-5.5-activity-v2"}])"};

// The step: asks the capability twice, hashes, and uses a second file of the bundle.
constexpr auto rank_source = std::string_view{R"lua(
local first = capability.call("count", {})
local second = capability.call("count", { fail = input.fail, hang = input.hang })
return { first = first.n, second = second.n, id = hash.sha256(input.text), twice = require("util").twice(21) }
)lua"};

constexpr auto call_rank = std::string_view{R"lua(
local out = workflow.activity("go", "rank", workflow.input(), { retry = { max_attempts = 2, initial_ms = 10 } })
return workflow.complete(out)
)lua"};

struct bundle_spec {
  std::string_view name_{"ranked"};
  std::string_view main_{call_rank};
  std::string_view activities_{rank_step};
  std::string_view needs_{R"([{"capability":"count"}])"};
  std::string_view children_{"[]"};
  std::string_view source_{rank_source};
};

auto write_bundle(workspace const& space, bundle_spec const& spec) -> void {
  auto const folder = std::filesystem::path{spec.name_};
  space.write(folder / "bundle.json", centurion::engine::testing::manifest_text({.name_           = spec.name_,
                                                                                 .engine_version_ = "lua-5.5-v15",
                                                                                 .needs_          = spec.needs_,
                                                                                 .children_       = spec.children_,
                                                                                 .activities_     = spec.activities_}));
  space.write(folder / "main.lua", spec.main_);
  space.write(folder / "steps" / "rank.lua", spec.source_);
  space.write(folder / "util.lua", "return { twice = function(x) return x * 2 end }");
}

auto open(std::shared_ptr<seen> record, bool runs_steps = true, std::filesystem::path const& database = ":memory:")
    -> rt::runtime {
  auto opened = rt::runtime::open(rt::runtime_options{.database_               = {.path_ = database},
                                                      .capabilities_           = {std::make_shared<counter>(std::move(record))},
                                                      .runs_bundle_activities_ = runs_steps});
  REQUIRE(opened.has_value());
  return std::move(*opened);
}

auto install(rt::runtime& host, workspace const& space) -> std::expected<std::vector<rt::installed_bundle_report>, rt::error> {
  return rt::install_bundles(host.bundles(), space.path(), [&host] { return host.new_identifier(); }, rt::utc_now());
}

auto start(rt::runtime& host, std::string_view name, std::string input = R"({"text":"abc"})")
    -> std::expected<st::workflow_run, rt::error> {
  return rt::start_bundle_run(host, rt::bundle_start{.name_        = std::string{name},
                                                     .input_json_  = std::move(input),
                                                     .principal_   = "local",
                                                     .request_key_ = host.new_identifier()});
}

auto settle(rt::runtime& host, std::string const& run_id) -> st::workflow_run {
  auto settled = host.run_until_settled(run_id, std::chrono::seconds{20});
  REQUIRE(settled.has_value());
  REQUIRE(settled->run_.has_value());
  INFO(settled->run_->error_json_.value_or(""));
  return *settled->run_;
}

auto rows(rt::runtime& host, std::string_view sql) -> std::vector<std::string> {
  sqlite3_stmt* query = nullptr;
  REQUIRE(sqlite3_prepare_v2(host.database().native_handle(), std::string{sql}.c_str(), -1, &query, nullptr) == SQLITE_OK);
  auto out = std::vector<std::string>{};
  while (sqlite3_step(query) == SQLITE_ROW) {
    auto const* text = sqlite3_column_text(query, 0);
    out.emplace_back(text == nullptr ? "NULL" : reinterpret_cast<char const*>(text));
  }
  sqlite3_finalize(query);
  return out;
}

constexpr auto ranked = std::string_view{
    R"({"first":1,"id":"ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad","second":2,"twice":42})"};

auto evaluate_into(workflow::evaluator evaluator, workflow::evaluation_context context,
                   std::optional<workflow::evaluation_result>& result) -> centurion::engine::async::task<void> {
  result = co_await evaluator(std::move(context));
}

} // namespace

TEST_CASE("a workflow calls its bundle's own step, which runs over the run's grants", "[runtime][bundle_step]") {
  auto const space = workspace{};
  write_bundle(space, {});
  auto record = std::make_shared<seen>();
  auto host   = open(record);
  REQUIRE(install(host, space).has_value());

  auto const run = start(host, "ranked");
  INFO((run ? std::string_view{} : run.error().message()));
  REQUIRE(run.has_value());
  auto const done = settle(host, run->id_);
  CHECK(done.status_ == st::run_status::completed);
  CHECK(done.result_json_ == std::optional<std::string>{ranked});
  CHECK(rows(host, "SELECT activity_type || ' ' || effect_class || ' ' || json_extract(input_json, '$.step') FROM activities") ==
        std::vector<std::string>{"bundle_step@1 idempotent rank"});
  // A capability can tell the bundle's code from the host's own activities.
  CHECK(record->activities_ == std::vector<std::string>{"bundle_step@1", "bundle_step@1"});

  // A replay reads the step's result and runs no step code.
  auto const replayed = host.replay(run->id_);
  REQUIRE(replayed.has_value());
  CHECK(replayed->verdict_ == workflow::replay_verdict::consistent);
  CHECK(record->calls_ == 2);
}

TEST_CASE("a bundle's step is retried call by call", "[runtime][bundle_step]") {
  auto const space = workspace{};
  write_bundle(space, {});
  auto record = std::make_shared<seen>();
  auto host   = open(record);
  REQUIRE(install(host, space).has_value());
  auto const run = start(host, "ranked", R"({"text":"abc","fail":true})");
  REQUIRE(run.has_value());
  auto const done = settle(host, run->id_);
  CHECK(done.status_ == st::run_status::completed);
  // The finished first call is not made again; the failed second one is.
  CHECK(record->calls_ == 3);
  CHECK(done.result_json_.value_or("").contains(R"("first":1)"));
  CHECK(done.result_json_.value_or("").contains(R"("second":3)"));
}

TEST_CASE("a step runs the code the database holds, in a runtime opened later", "[runtime][bundle_step]") {
  auto const space = workspace{};
  write_bundle(space, {});
  auto run_id = std::string{};
  {
    auto host = open(std::make_shared<seen>(), true, space.path() / "engine.db");
    REQUIRE(install(host, space).has_value());
    auto const run = start(host, "ranked");
    REQUIRE(run.has_value());
    run_id = run->id_;
  }
  space.write("ranked/steps/rank.lua", "return {}");
  auto host = open(std::make_shared<seen>(), true, space.path() / "engine.db");
  REQUIRE(host.recover().has_value());
  CHECK(settle(host, run_id).result_json_ == std::optional<std::string>{ranked});
}

TEST_CASE("a step cut off half way runs again, without the call that had finished", "[runtime][bundle_step]") {
  auto const space = workspace{};
  write_bundle(space, {});
  auto record = std::make_shared<seen>();
  auto run_id = std::string{};
  {
    auto host = open(record, true, space.path() / "engine.db");
    REQUIRE(install(host, space).has_value());
    auto const run = start(host, "ranked", R"({"text":"abc","hang":true})");
    REQUIRE(run.has_value());
    run_id = run->id_;
    REQUIRE(host.start().has_value());
    auto const limit = std::chrono::steady_clock::now() + std::chrono::seconds{10};
    while (record->calls_ < 2 && std::chrono::steady_clock::now() < limit) {
      std::this_thread::sleep_for(std::chrono::milliseconds{5});
    }
    REQUIRE(record->calls_ == 2);
    host.stop();
  }
  auto host = open(record, true, space.path() / "engine.db");
  REQUIRE(host.recover().has_value());
  auto const done = settle(host, run_id);
  CHECK(done.status_ == st::run_status::completed);
  CHECK(record->calls_ == 3);
  CHECK(done.result_json_.value_or("").contains(R"("first":1)"));
  CHECK(done.result_json_.value_or("").contains(R"("second":3)"));
}

TEST_CASE("a step holds only what its run holds", "[runtime][bundle_step]") {
  auto const space = workspace{};
  write_bundle(space, {.needs_ = "[]"});
  auto record = std::make_shared<seen>();
  auto host   = open(record);
  REQUIRE(install(host, space).has_value());
  auto const run = start(host, "ranked");
  REQUIRE(run.has_value());
  auto const done = settle(host, run->id_);
  CHECK(done.status_ == st::run_status::failed);
  CHECK(done.error_json_.value_or("").contains("capability_not_granted"));
  CHECK(record->calls_ == 0);
}

TEST_CASE("a child runs its own step over its parent's grants, and only its own", "[runtime][bundle_step]") {
  auto const space = workspace{};
  write_bundle(space, {.name_ = "leaf"});
  write_bundle(space, {.name_       = "parent",
                       .main_       = R"lua(local child = workflow.child("one", "leaf", workflow.input())
local ok, err = workflow.try_activity("mine", "rank", "{}")
workflow.complete(json.encode({ child = json.decode(child), own = ok == nil, err = err }))
)lua",
                       .activities_ = "[]",
                       .children_   = R"(["leaf@1"])"});
  auto host = open(std::make_shared<seen>());
  REQUIRE(install(host, space).has_value());
  auto const run = start(host, "parent");
  REQUIRE(run.has_value());
  auto const done = settle(host, run->id_);
  // `rank` is the leaf's step; to the parent, which declares none, it is an unknown contract.
  CHECK(done.status_ == st::run_status::failed);
  CHECK(done.error_json_.value_or("").contains("unknown_contract"));
  CHECK(rows(host, "SELECT count(*) FROM activities WHERE activity_type = 'bundle_step@1'") == std::vector<std::string>{"1"});
}

TEST_CASE("a host that runs no bundle code refuses the start, and a child's step", "[runtime][bundle_step]") {
  auto const space = workspace{};
  write_bundle(space, {.name_ = "leaf"});
  write_bundle(space, {.name_       = "parent",
                       .main_       = R"lua(workflow.complete(workflow.child("one", "leaf", workflow.input())))lua",
                       .activities_ = "[]",
                       .children_   = R"(["leaf@1"])"});
  auto record = std::make_shared<seen>();
  auto host   = open(record, false);
  REQUIRE(install(host, space).has_value());

  auto const refused = start(host, "leaf");
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error().message().starts_with("bundle_activities_refused\n"));

  auto const run = start(host, "parent");
  REQUIRE(run.has_value());
  auto const done = settle(host, run->id_);
  CHECK(done.status_ == st::run_status::failed);
  CHECK(done.error_json_.value_or("").contains("bundle_activities_refused"));
  CHECK(record->calls_ == 0);
}

TEST_CASE("the manifest names its activities among the bundle's own files", "[runtime][manifest][bundle_step]") {
  auto const parse = [](std::string_view activities, std::string_view engine = "lua-5.5-v15") {
    return rt::parse_bundle_manifest(
        centurion::engine::testing::manifest_text({.name_ = "b", .engine_version_ = engine, .activities_ = activities}));
  };
  CHECK(parse(rank_step).has_value());
  CHECK(parse("[]").has_value());
  CHECK(parse("[]", "lua-5.5-v9").has_value());
  CHECK(parse("[]", "lua-5.5-v13").has_value());
  auto const entry = [](std::string_view name, std::string_view module, std::string_view surface) {
    return std::format(R"([{{"name":"{}","module":"{}","surface":"{}"}}])", name, module, surface);
  };
  auto const v1       = std::string_view{"lua-5.5-activity-v1"};
  auto const too_many = [&] {
    auto text = std::string{"["};
    for (int index = 0; index < 17; ++index) {
      text += std::format(R"({}{{"name":"s{}","module":"m","surface":"{}"}})", index == 0 ? "" : ",", index, v1);
    }
    return text + "]";
  }();
  for (auto const& [activities, expected] : std::array{
           std::pair{std::string{"{}"}, std::string_view{"activities must be an array"}},
           std::pair{entry("a.b", "m", v1), std::string_view{"1 to 64 characters of a-z, 0-9 and '_'"}},
           std::pair{entry("a@1", "m", v1), std::string_view{"1 to 64 characters of a-z, 0-9 and '_'"}},
           std::pair{entry("a", "M", v1), std::string_view{"module"}},
           std::pair{entry("a", "m", "lua-5.5-activity-v9"), std::string_view{"lua-5.5-activity-v9"}},
           std::pair{std::string{R"([{"name":"a","module":"m"}])"}, std::string_view{"surface"}},
           std::pair{std::format(R"([{{"name":"a","module":"m","surface":"{0}","x":1}}])", v1), std::string_view{"x"}},
           std::pair{
               std::format(R"([{{"name":"a","module":"m","surface":"{0}"}},{{"name":"a","module":"n","surface":"{0}"}}])", v1),
               std::string_view{"a"}},
           std::pair{too_many, std::string_view{"at most 16"}},
       }) {
    auto const refused = parse(activities);
    INFO(activities);
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().message().find(expected) != std::string_view::npos);
  }
  // An engine that does not know the field does not serve this surface either, so it leaves such a run waiting.
  for (auto const* engine : {"lua-5.5-v10", "lua-5.5-v13", "lua-5.5-v14"}) {
    auto const old = parse(rank_step, engine);
    INFO(engine);
    REQUIRE_FALSE(old.has_value());
    CHECK(old.error().message().find("lua-5.5-v15") != std::string_view::npos);
  }
}

TEST_CASE("an activity whose file the bundle does not have is refused at install", "[runtime][bundle_step]") {
  auto const space = workspace{};
  write_bundle(space, {.activities_ = R"([{"name":"rank","module":"steps.gone","surface":"lua-5.5-activity-v1"}])"});
  auto host    = open(std::make_shared<seen>());
  auto refused = install(host, space);
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error().message().find("steps.gone") != std::string_view::npos);
}

TEST_CASE("a host may put a stand-in in place of a bundle's step", "[runtime][bundle_step][stand_in]") {
  auto const space = workspace{};
  write_bundle(space, {});
  auto record = std::make_shared<seen>();
  auto asked  = std::make_shared<std::vector<std::string>>();
  auto answer = std::make_shared<bool>(true);

  auto options = rt::runtime_options{
      .database_ = {.path_ = ":memory:"}, .capabilities_ = {std::make_shared<counter>(record)}, .runs_bundle_activities_ = true};
  options.bundle_activity_stand_in_ =
      [asked,
       answer](rt::bundle_activity_attempt const& attempt) -> std::optional<centurion::engine::activity::execution_result> {
    asked->push_back(std::format("{} {} {}", attempt.name_, attempt.context_.claim_.activity_.command_key_, attempt.input_json_));
    if (!*answer) {
      return std::nullopt;
    }
    return centurion::engine::activity::execution_result{.status_      = centurion::engine::activity::execution_status::succeeded,
                                                         .result_json_ = R"({"stood":"in"})",
                                                         .error_class_ = {},
                                                         .error_message_ = {},
                                                         .error_json_    = std::nullopt,
                                                         .retry_after_   = std::nullopt};
  };
  auto opened = rt::runtime::open(std::move(options));
  REQUIRE(opened.has_value());
  auto& host = *opened;
  REQUIRE(install(host, space).has_value());
  auto const digest = rt::read_installed_content(host, "ranked", 1, "local").value().content_sha256_;

  auto const stood = start(host, "ranked");
  REQUIRE(stood.has_value());
  CHECK(settle(host, stood->id_).result_json_ == std::optional<std::string>{R"({"stood":"in"})"});
  CHECK(*asked == std::vector<std::string>{R"(rank go {"text":"abc"})"});
  CHECK(record->calls_ == 0);
  CHECK(rows(host, "SELECT activity_type FROM activities") == std::vector<std::string>{"bundle_step@1"});

  // Nothing returned: the bundle's own code runs.
  *answer        = false;
  auto const ran = start(host, "ranked");
  REQUIRE(ran.has_value());
  CHECK(settle(host, ran->id_).result_json_ == std::optional<std::string>{ranked});
  CHECK(record->calls_ == 2);
  CHECK(rt::read_installed_content(host, "ranked", 1, "local").value().content_sha256_ == digest);
}

TEST_CASE("a step's failure names the step, the file and line, and the limit met", "[runtime][bundle_step][failure]") {
  auto const failed = [](std::string_view source) {
    auto const space = workspace{};
    write_bundle(space, {.source_ = source});
    auto host = open(std::make_shared<seen>());
    REQUIRE(install(host, space).has_value());
    auto const run = start(host, "ranked");
    REQUIRE(run.has_value());
    auto const done = settle(host, run->id_);
    CHECK(done.status_ == st::run_status::failed);
    return done.error_json_.value_or("");
  };
  auto const raised = failed("local x = 1\nerror('boom')");
  INFO(raised);
  CHECK(raised.contains("step rank: steps.rank:2: boom"));
  auto const coded = failed("error({ code = 'no_units', message = 'nothing to rank' })");
  INFO(coded);
  CHECK(coded.contains(R"("code":"no_units")"));
  CHECK(coded.contains("step rank: nothing to rank"));
  auto const endless = failed("while true do end");
  INFO(endless);
  CHECK(endless.contains("step rank: the activity's instruction limit of 100000000 was reached"));
  auto const huge = failed("local t = {} for i = 1, 100 do t[i] = string.rep('a', 1000000) .. i end");
  INFO(huge);
  CHECK(huge.contains("step rank: the activity's memory limit of 67108864 bytes was reached"));
}

TEST_CASE("a step's file that does not parse is refused at install", "[runtime][bundle_step][failure]") {
  auto const space = workspace{};
  write_bundle(space, {.source_ = "local x = 1\nreturn {"});
  auto host    = open(std::make_shared<seen>());
  auto refused = install(host, space);
  REQUIRE_FALSE(refused.has_value());
  INFO(refused.error().message());
  CHECK(refused.error().message().find("activity rank: steps.rank:2:") != std::string_view::npos);
}

TEST_CASE("try_activity does not return a host's refusal as a value", "[runtime][bundle_step][failure]") {
  auto const space = workspace{};
  write_bundle(space, {.name_ = "leaf", .main_ = R"lua(local ok = workflow.try_activity("go", "rank", workflow.input())
workflow.complete(json.encode({ went_on = true }))
)lua"});
  write_bundle(space, {.name_       = "parent",
                       .main_       = R"lua(workflow.complete(workflow.child("one", "leaf", workflow.input())))lua",
                       .activities_ = "[]",
                       .children_   = R"(["leaf@1"])"});
  auto host = open(std::make_shared<seen>(), false);
  REQUIRE(install(host, space).has_value());
  auto const run = start(host, "parent");
  REQUIRE(run.has_value());
  auto const done = settle(host, run->id_);
  CHECK(done.status_ == st::run_status::failed);
  CHECK(done.error_json_.value_or("").contains("bundle_activities_refused"));
}

// Evaluated on this thread: the parser's recursion at its deepest does not fit a runtime thread's stack under a sanitizer.
TEST_CASE("a step's input nested to the limit is refused where it is called", "[runtime][bundle_step][failure]") {
  auto evaluator = centurion::engine::lua::make_evaluator(
      centurion::engine::lua::host_api::durable_v15,
      centurion::engine::lua::contract_resolver{[](std::string_view) { return centurion::engine::lua::contract_lookup{}; }},
      centurion::engine::lua::sandbox_limits{});
  REQUIRE(evaluator.has_value());
  auto context                = workflow::evaluation_context{};
  context.definition_.source_ = R"lua(local deep = string.rep("[", 256) .. string.rep("]", 256)
workflow.complete(workflow.activity("go", "rank", deep))
)lua";
  context.run_.input_json_    = "{}";
  context.bundle_activities_  = {"rank"};
  auto executor               = centurion::engine::async::manual_executor{};
  auto scope                  = centurion::engine::async::task_scope{executor};
  auto result                 = std::optional<workflow::evaluation_result>{};
  REQUIRE(scope.spawn(evaluate_into(*evaluator, std::move(context), result)));
  CHECK(scope.join().failures_.empty());
  REQUIRE(result.has_value());
  CHECK(result->status_ == workflow::evaluation_status::failed);
  auto const error = result->error_json_.value_or("");
  INFO(error);
  CHECK(error.contains("invalid_argument"));
  CHECK(error.contains("nested too deep"));
}

TEST_CASE("a stand-in that throws fails the step with what it said", "[runtime][bundle_step][stand_in]") {
  auto const space = workspace{};
  write_bundle(space, {});
  auto options = rt::runtime_options{.database_ = {.path_ = ":memory:"}, .runs_bundle_activities_ = true};
  options.bundle_activity_stand_in_ =
      [](rt::bundle_activity_attempt const&) -> std::optional<centurion::engine::activity::execution_result> {
    throw std::runtime_error("no answer scripted");
  };
  options.capabilities_ = {std::make_shared<counter>(std::make_shared<seen>())};
  auto opened           = rt::runtime::open(std::move(options));
  REQUIRE(opened.has_value());
  REQUIRE(install(*opened, space).has_value());
  auto const run = start(*opened, "ranked");
  REQUIRE(run.has_value());
  auto const done = settle(*opened, run->id_);
  CHECK(done.status_ == st::run_status::failed);
  INFO(done.error_json_.value_or(""));
  CHECK(done.error_json_.value_or("").contains("step rank: the host's stand-in failed: no answer scripted"));
}

TEST_CASE("a step cannot make its own failure read as a host's refusal", "[runtime][bundle_step][failure]") {
  auto const space = workspace{};
  write_bundle(space, {.main_   = R"lua(local value, failure = workflow.try_activity("go", "rank", workflow.input())
workflow.complete(json.encode({ code = json.decode(failure).code }))
)lua",
                       .source_ = "error({ code = 'bundle_activities_refused', message = 'no', fatal = true })"});
  auto host = open(std::make_shared<seen>());
  REQUIRE(install(host, space).has_value());
  auto const run = start(host, "ranked");
  REQUIRE(run.has_value());
  auto const done = settle(host, run->id_);
  CHECK(done.status_ == st::run_status::completed);
  CHECK(done.result_json_ == std::optional<std::string>{R"({"code":"bundle_activities_refused"})"});
}
