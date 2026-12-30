// Verifies capability grants through a whole runtime: a script run holds the grants it asked for, a bundle
// run the bundle's, a child and a detached run what their parent holds, the host's policy may refuse them, the
// runtime serves one capability per name, and a run's grants never change.
#include <catch2/catch_test_macros.hpp>
#include <sqlite3.h>

import centurion.engine.async;
import centurion.engine.capability;
import centurion.engine.json;
import centurion.engine.runtime;
import centurion.engine.store;
import std;

#include "manifest_testing.hpp"

namespace {

namespace cap  = centurion::engine::capability;
namespace json = centurion::engine::json;
namespace rt   = centurion::engine::runtime;
namespace st   = centurion::engine::store;

class workspace {
  std::filesystem::path _path;

public:
  workspace()
      : _path(std::filesystem::temp_directory_path() /
              std::format("centurion-grants-{}", std::chrono::steady_clock::now().time_since_epoch().count())) {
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

class clock_capability final : public cap::capability {
  cap::capability_descriptor _descriptor{.name_                 = "clock",
                                         .version_              = 1,
                                         .input_schema_digest_  = "in",
                                         .output_schema_digest_ = "out",
                                         .limits_schema_digest_ = "limits",
                                         .default_              = cap::call_default::run_again,
                                         .implementation_       = "fake"};

public:
  [[nodiscard]] auto descriptor() const -> cap::capability_descriptor const& override {
    return _descriptor;
  }
  auto call(cap::capability_context, json::value, json::value) -> centurion::engine::async::task<cap::call_outcome> override {
    co_return cap::capability_result{.value_    = json::document::parse(R"({"now":1})").value(),
                                     .recorded_ = json::document::parse(R"({"now":1})").value()};
  }
};

// Every bundle may start `leaf`, which is what the parents here start.
auto manifest(std::string_view name, std::string_view engine_version, std::string_view needs) -> std::string {
  return centurion::engine::testing::manifest_text(
      {.name_ = name, .engine_version_ = engine_version, .needs_ = needs.empty() ? "[]" : needs, .children_ = R"(["leaf@1"])"});
}

auto open(rt::runtime_options options = {}) -> rt::runtime {
  options.database_ = st::options{.path_ = ":memory:"};
  auto opened       = rt::runtime::open(std::move(options));
  REQUIRE(opened.has_value());
  return std::move(*opened);
}

auto install(rt::runtime& host, std::filesystem::path const& directory)
    -> std::expected<std::vector<rt::installed_bundle_report>, rt::error> {
  return rt::install_bundles(host.bundles(), directory, [&host] { return host.new_identifier(); }, rt::utc_now());
}

auto rows(rt::runtime& host, std::string_view sql) -> std::vector<std::string> {
  sqlite3_stmt* query = nullptr;
  REQUIRE(sqlite3_prepare_v2(host.database().native_handle(), std::string{sql}.c_str(), -1, &query, nullptr) == SQLITE_OK);
  auto out = std::vector<std::string>{};
  while (sqlite3_step(query) == SQLITE_ROW) {
    out.emplace_back(reinterpret_cast<char const*>(sqlite3_column_text(query, 0)));
  }
  sqlite3_finalize(query);
  return out;
}

auto grant(std::string name, std::string limits = "{}") -> st::capability_grant {
  return {.capability_ = std::move(name), .limits_json_ = std::move(limits)};
}

} // namespace

TEST_CASE("grants parse from the manifest shape, canonical and sorted", "[runtime][grant]") {
  auto parsed = rt::parse_grants_json(R"([{"capability":"kv.lookup","limits":{ "keys" : ["a"] }},{"capability":"clock"}])");
  REQUIRE(parsed.has_value());
  CHECK(*parsed == std::vector{grant("clock"), grant("kv.lookup", R"({"keys":["a"]})")});
  for (auto const& [text, expected] : std::array{
           std::pair{std::string_view{R"({})"}, std::string_view{"must be an array"}},
           std::pair{std::string_view{R"([{"capability":"Bad"}])"}, std::string_view{"1 to 64 characters"}},
           std::pair{std::string_view{R"([{"capability":"a","limits":[]}])"}, std::string_view{"must be a JSON object"}},
           std::pair{std::string_view{R"([{"capability":"a","extra":1}])"}, std::string_view{"unknown grant key"}},
           std::pair{std::string_view{R"([{"limits":{}}])"}, std::string_view{"must name its capability"}},
           std::pair{std::string_view{R"([{"capability":"a"},{"capability":"a"}])"}, std::string_view{"granted twice"}},
       }) {
    auto refused = rt::parse_grants_json(text);
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().message().find(expected) != std::string_view::npos);
  }
}

TEST_CASE("a script run holds the grants it was started with, and they never change", "[runtime][grant]") {
  auto host = open();
  auto run =
      rt::start_script_run(host, rt::script_start{.source_    = "workflow.complete('{}')",
                                                  .name_      = "granted",
                                                  .principal_ = "local",
                                                  .grants_    = {grant("kv.lookup", R"({ "keys": ["a"] })"), grant("clock")}});
  REQUIRE(run.has_value());
  CHECK(host.workflows().grants(run->id_).value() == std::vector{grant("clock"), grant("kv.lookup", R"({"keys":["a"]})")});

  auto plain =
      rt::start_script_run(host, rt::script_start{.source_ = "workflow.complete('{}')", .name_ = "plain", .principal_ = "local"});
  REQUIRE(plain.has_value());
  CHECK(host.workflows().grants(plain->id_).value().empty());

  char* message = nullptr;
  CHECK(sqlite3_exec(host.database().native_handle(), "UPDATE run_capability_grants SET limits_json = '{}'", nullptr, nullptr,
                     &message) != SQLITE_OK);
  sqlite3_free(message);
  CHECK(sqlite3_exec(host.database().native_handle(), "DELETE FROM run_capability_grants", nullptr, nullptr, &message) !=
        SQLITE_OK);
  sqlite3_free(message);

  auto bad = rt::start_script_run(host, rt::script_start{.source_    = "workflow.complete('{}')",
                                                         .name_      = "bad",
                                                         .principal_ = "local",
                                                         .grants_    = {grant("kv.lookup", "[1]")}});
  REQUIRE_FALSE(bad.has_value());
  CHECK(bad.error().code() == rt::error_code::invalid);
}

TEST_CASE("a bundle's grants are frozen with it and granted to its runs", "[runtime][grant][bundle]") {
  workspace space;
  space.write("granted/bundle.json", manifest("granted", "lua-5.5-v5", R"([{"capability":"clock"}])"));
  space.write("granted/main.lua", "workflow.complete('{}')");
  auto host = open();
  REQUIRE(install(host, space.path() / "granted").has_value());
  auto bundle = host.bundles().find("granted", 1);
  REQUIRE(bundle.has_value());
  REQUIRE(bundle->has_value());
  CHECK((**bundle).identity_.grants_ == std::vector{grant("clock")});

  auto run = rt::start_bundle_run(host, rt::bundle_start{.name_ = "granted", .principal_ = "local", .request_key_ = "one"});
  REQUIRE(run.has_value());
  CHECK(host.workflows().grants(run->id_).value() == std::vector{grant("clock")});

  // The grants are part of what the version means: changing them needs a new version.
  space.write("granted/bundle.json", manifest("granted", "lua-5.5-v5", R"([{"capability":"clock"},{"capability":"kv.lookup"}])"));
  auto changed = install(host, space.path() / "granted");
  REQUIRE_FALSE(changed.has_value());
  CHECK(changed.error().code() == rt::error_code::conflict);
}

TEST_CASE("the host's grant policy may refuse a start's grants", "[runtime][grant][policy]") {
  workspace space;
  space.write("wide/bundle.json", manifest("wide", "lua-5.5-v5", R"([{"capability":"process.exec"}])"));
  space.write("wide/main.lua", "workflow.complete('{}')");
  auto seen = std::make_shared<std::vector<std::string>>();
  auto host = open(rt::runtime_options{
      .grant_policy_ = [seen](std::string_view                      principal,
                              std::span<const st::capability_grant> grants) -> std::expected<void, std::string> {
        seen->emplace_back(principal);
        if (std::ranges::contains(grants, std::string{"process.exec"}, &st::capability_grant::capability_)) {
          return std::unexpected(std::string{"no process execution here"});
        }
        return {};
      }});
  REQUIRE(install(host, space.path() / "wide").has_value());

  auto bundled = rt::start_bundle_run(host, rt::bundle_start{.name_ = "wide", .principal_ = "local", .request_key_ = "one"});
  REQUIRE_FALSE(bundled.has_value());
  CHECK(bundled.error().code() == rt::error_code::refused);
  CHECK(bundled.error().message() == "grant_refused\nno process execution here");

  auto scripted = rt::start_script_run(
      host, rt::script_start{
                .source_ = "workflow.complete('{}')", .name_ = "s", .principal_ = "local", .grants_ = {grant("process.exec")}});
  REQUIRE_FALSE(scripted.has_value());
  CHECK(scripted.error().message().starts_with("grant_refused\n"));

  auto allowed = rt::start_script_run(
      host,
      rt::script_start{.source_ = "workflow.complete('{}')", .name_ = "s", .principal_ = "local", .grants_ = {grant("clock")}});
  CHECK(allowed.has_value());
  CHECK(*seen == std::vector<std::string>{"local", "local", "local"});
}

TEST_CASE("child and detached runs hold what their parent holds", "[runtime][grant][children]") {
  workspace space;
  space.write("leaf/bundle.json", manifest("leaf", "lua-5.5-v6", ""));
  space.write("leaf/main.lua", "workflow.complete('{}')");
  space.write("tree/bundle.json",
              manifest("tree", "lua-5.5-v6", R"([{"capability":"clock"},{"capability":"kv.lookup","limits":{"keys":["a"]}}])"));
  space.write("tree/main.lua", R"lua(
workflow.child("one", "leaf", "{}")
workflow.start("later", "leaf", "{}")
workflow.complete("{}")
)lua");
  auto host = open();
  REQUIRE(install(host, space.path()).has_value());
  auto run = rt::start_bundle_run(host, rt::bundle_start{.name_ = "tree", .principal_ = "local", .request_key_ = "one"});
  REQUIRE(run.has_value());
  auto settled = host.run_until_settled(run->id_, std::chrono::seconds{20});
  REQUIRE(settled.has_value());
  REQUIRE(settled->run_.has_value());
  INFO(settled->run_->error_json_.value_or(""));
  CHECK(settled->run_->status_ == st::run_status::completed);

  // Three runs: the tree, its child and the run it started; each holds the tree's two grants.
  CHECK(rows(host, "SELECT count(*) FROM workflow_runs") == std::vector<std::string>{"3"});
  CHECK(rows(host, "SELECT count(*) FROM run_capability_grants WHERE capability = 'clock'") == std::vector<std::string>{"3"});
  CHECK(rows(host, R"(SELECT DISTINCT limits_json FROM run_capability_grants WHERE capability = 'kv.lookup')") ==
        std::vector<std::string>{R"({"keys":["a"]})"});
}

TEST_CASE("on lua-5.5-v11 a child and a started run may name the parent's grants they hold", "[runtime][grant][children][v11]") {
  workspace space;
  space.write("leaf/bundle.json", manifest("leaf", "lua-5.5-v11", ""));
  space.write("leaf/main.lua", "workflow.complete('{}')");
  space.write("tree/bundle.json",
              manifest("tree", "lua-5.5-v11", R"([{"capability":"clock"},{"capability":"kv.lookup","limits":{"keys":["a"]}}])"));
  space.write("tree/main.lua", R"lua(
local group = workflow.children("group", {
  workflow = "leaf", on_failure = "collect_all", grants = { "clock" },
  items = {
    { key = "inherits", input = "{}" },
    { key = "kv", input = "{}", grants = { "kv.lookup" } },
    { key = "none", input = "{}", grants = {} },
    { key = "missing", input = "{}", grants = { "process.exec" } },
  },
})
workflow.child("one", "leaf", "{}", { grants = { "kv.lookup", "kv.lookup" } })
local started = workflow.start("later", "leaf", "{}", { grants = { "clock" } })
local refused, why = workflow.start("refused", "leaf", "{}", { grants = { "process.exec" } })
workflow.complete(json.encode({ outcome = table.concat({
  group.succeeded, group.failures[1].key, group.failures[1].status, json.decode(group.failures[1].error).code,
  tostring(started ~= nil), tostring(refused == nil), json.decode(why).code }, " ") }))
)lua");
  auto host = open();
  REQUIRE(install(host, space.path()).has_value());
  auto run = rt::start_bundle_run(host, rt::bundle_start{.name_ = "tree", .principal_ = "local", .request_key_ = "v11"});
  REQUIRE(run.has_value());
  auto settled = host.run_until_settled(run->id_, std::chrono::seconds{20});
  REQUIRE(settled.has_value());
  REQUIRE(settled->run_.has_value());
  INFO(settled->run_->error_json_.value_or(""));
  REQUIRE(settled->run_->status_ == st::run_status::completed);
  CHECK(settled->run_->result_json_.value_or("") ==
        R"({"outcome":"3 missing refused capability_not_granted true true capability_not_granted"})");

  // Each child holds the named part of its parent's grants, with the parent's limits; the group's default applies
  // to an item that names none, and an empty list drops them all.
  auto const held = [&](std::string_view item) {
    return rows(host, std::format("SELECT coalesce(group_concat(g.capability || g.limits_json, ' '), '') FROM "
                                  "(SELECT g.capability, g.limits_json FROM workflow_child_items AS i "
                                  "JOIN run_capability_grants AS g ON g.run_id = i.child_run_id "
                                  "WHERE i.item_key = '{}' ORDER BY g.capability) AS g",
                                  item));
  };
  CHECK(held("inherits") == std::vector<std::string>{"clock{}"});
  CHECK(held("kv") == std::vector<std::string>{R"(kv.lookup{"keys":["a"]})"});
  CHECK(held("none") == std::vector<std::string>{""});
  CHECK(held("child") == std::vector<std::string>{R"(kv.lookup{"keys":["a"]})"});
  CHECK(rows(host, "SELECT grant_names_json FROM workflow_child_items WHERE item_key = 'missing'") ==
        std::vector<std::string>{R"(["process.exec"])"});
  CHECK(rows(host, "SELECT g.capability FROM workflow_runs AS r JOIN run_capability_grants AS g ON g.run_id = r.id "
                   "WHERE r.started_by_command_key = 'later'") == std::vector<std::string>{"clock"});
  CHECK(rows(host, "SELECT count(*) FROM workflow_runs WHERE started_by_command_key = 'refused'") ==
        std::vector<std::string>{"0"});
}

TEST_CASE("before lua-5.5-v11 grants are ignored, and on it a malformed list is an error", "[runtime][grant][children][v11]") {
  workspace space;
  space.write("leaf/bundle.json", manifest("leaf", "lua-5.5-v10", ""));
  space.write("leaf/main.lua", "workflow.complete('{}')");
  auto const tree = [&](std::string name, std::string_view version, std::string_view script) {
    space.write(name + "/bundle.json", manifest(name, version, R"([{"capability":"clock"},{"capability":"kv.lookup"}])"));
    space.write(name + "/main.lua", script);
  };
  tree("old", "lua-5.5-v10", R"lua(
workflow.child("one", "leaf", "{}", { grants = { "clock" } })
workflow.complete("{}")
)lua");
  // Each malformed call raises an error before it issues a command, so the script catches it and reports the message.
  tree("badname", "lua-5.5-v11", R"lua(
local ok, err = pcall(workflow.child, "one", "leaf", "{}", { grants = { "Not A Name" } })
workflow.complete(json.encode({ err = err }))
)lua");
  tree("badoption", "lua-5.5-v11", R"lua(
local ok, err = pcall(workflow.start, "one", "leaf", "{}", { grant = { "clock" } })
workflow.complete(json.encode({ err = err }))
)lua");
  tree("badlist", "lua-5.5-v11", R"lua(
local ok, err = pcall(workflow.children, "g", { workflow = "leaf", on_failure = "collect_all", grants = "clock",
  items = { { key = "a", input = "{}" } } })
workflow.complete(json.encode({ err = err }))
)lua");
  auto host = open();
  REQUIRE(install(host, space.path()).has_value());
  auto const settle = [&](std::string name) {
    auto run = rt::start_bundle_run(host, rt::bundle_start{.name_ = name, .principal_ = "local", .request_key_ = name});
    REQUIRE(run.has_value());
    auto settled = host.run_until_settled(run->id_, std::chrono::seconds{20});
    REQUIRE(settled.has_value());
    REQUIRE(settled->run_.has_value());
    return *settled->run_;
  };

  auto old = settle("old");
  CHECK(old.status_ == st::run_status::completed);
  CHECK(rows(host, std::format("SELECT count(*) FROM workflow_runs AS r JOIN run_capability_grants AS g ON g.run_id = r.id "
                               "WHERE r.parent_run_id = '{}'",
                               old.id_)) == std::vector<std::string>{"2"});
  for (auto const& [name, message] : {std::pair{"badname", "workflow.child grant 1 must be a capability name"},
                                      std::pair{"badoption", "workflow.start takes only the option grants"},
                                      std::pair{"badlist", "workflow.children grants must be an array"}}) {
    auto caught = settle(name);
    INFO(name);
    CHECK(caught.status_ == st::run_status::completed);
    CHECK(caught.result_json_.value_or("").contains(message));
  }
}

TEST_CASE("named grants join a child group's digest only when present", "[runtime][grant][children][v11]") {
  auto       items = std::vector{st::child_item_request{.item_key_      = "a",
                                                        .workflow_ref_  = "leaf",
                                                        .definition_id_ = std::nullopt,
                                                        .input_json_    = "{}",
                                                        .refusal_json_  = std::nullopt}};
  auto const plain = st::child_group_digest(items);
  // The digest child groups recorded before grants existed: SHA-256 of "a\nleaf\n<sha256 of {}>\n".
  CHECK(plain == "7a16b67a1038de7513be7644d970afcc4819fbfc80952dda0cc27bb3a07cfc76");
  items.front().grant_names_ = std::vector<std::string>{"clock"};
  auto const named           = st::child_group_digest(items);
  items.front().grant_names_ = std::vector<std::string>{};
  auto const none            = st::child_group_digest(items);
  CHECK(named != plain);
  CHECK(none != plain);
  CHECK(none != named);
}

TEST_CASE("a descendant run can drop its lineage's grants but not add or widen one", "[runtime][grant][store]") {
  auto host = open();
  auto parent =
      rt::start_script_run(host, rt::script_start{.source_    = "workflow.complete('{}')",
                                                  .name_      = "p",
                                                  .principal_ = "local",
                                                  .grants_    = {grant("clock"), grant("kv.lookup", R"({"keys":["a"]})")}});
  REQUIRE(parent.has_value());
  auto const child = [&](std::optional<std::vector<st::capability_grant>> grants, std::string key) {
    auto const id = host.new_identifier();
    return host.workflows().create_run(st::new_workflow_run{.id_                    = id,
                                                            .definition_id_         = parent->definition_id_,
                                                            .parent_run_id_         = parent->id_,
                                                            .root_run_id_           = std::nullopt,
                                                            .continued_from_run_id_ = std::nullopt,
                                                            .history_generation_    = 0,
                                                            .parent_command_key_    = std::move(key),
                                                            .input_json_            = "{}",
                                                            .policy_snapshot_json_  = "{}",
                                                            .budget_snapshot_json_  = "{}",
                                                            .auto_resume_           = true,
                                                            .event_id_              = host.new_identifier(),
                                                            .correlation_id_        = id,
                                                            .started_payload_json_  = "{}",
                                                            .created_at_            = rt::utc_now(),
                                                            .grants_                = std::move(grants)});
  };
  auto narrowed = child(std::vector{grant("clock")}, "narrowed");
  REQUIRE(narrowed.has_value());
  CHECK(host.workflows().grants(narrowed->id_).value() == std::vector{grant("clock")});
  auto inherited = child(std::nullopt, "inherited");
  REQUIRE(inherited.has_value());
  CHECK(host.workflows().grants(inherited->id_).value().size() == 2U);
  auto added = child(std::vector{grant("process.exec")}, "added");
  REQUIRE_FALSE(added.has_value());
  CHECK(added.error().code() == st::error_code::invalid_data);
  auto widened = child(std::vector{grant("kv.lookup", R"({"keys":["a","b"]})")}, "widened");
  REQUIRE_FALSE(widened.has_value());
}

TEST_CASE("a runtime serves one capability per name", "[runtime][capability]") {
  auto host = open(rt::runtime_options{.capabilities_ = {std::make_shared<clock_capability>()}});
  REQUIRE(host.capabilities().find("clock") != nullptr);
  CHECK(host.capabilities().find("clock")->descriptor().implementation_ == "fake");

  auto twice = rt::runtime::open(
      rt::runtime_options{.database_     = st::options{.path_ = ":memory:"},
                          .capabilities_ = {std::make_shared<clock_capability>(), std::make_shared<clock_capability>()}});
  REQUIRE_FALSE(twice.has_value());
  CHECK(twice.error().code() == rt::error_code::registration);
  CHECK(twice.error().message().find("registered twice") != std::string_view::npos);
}

namespace {

// A bundle whose needs take two fields of its input.
auto blanked(std::string_view name, std::string_view children = "[]") -> std::string {
  return centurion::engine::testing::manifest_text(
      {.name_       = name,
       .required_   = R"({"work":"string","tool":"string"})",
       .additional_ = false,
       .needs_    = R"([{"capability":"kv.lookup","limits":{"root":{"from_input":"work"},"allow":["a",{"from_input":"tool"}]}},)"
                    R"({"capability":"clock"}])",
       .children_ = children});
}

auto held_by(rt::runtime& host, std::string const& run_id) -> std::vector<st::capability_grant> {
  auto held = host.workflows().grants(run_id);
  REQUIRE(held.has_value());
  return *held;
}

} // namespace

TEST_CASE("a start fills the blanks of its needs from the input", "[runtime][grant][blanks]") {
  workspace space;
  space.write("blank/bundle.json", blanked("blank"));
  space.write("blank/main.lua", "workflow.complete('{}')");
  auto seen             = std::make_shared<std::vector<std::string>>();
  auto options          = rt::runtime_options{};
  options.grant_policy_ = [seen](std::string_view,
                                 std::span<const st::capability_grant> grants) -> std::expected<void, std::string> {
    for (auto const& held : grants) {
      seen->push_back(held.limits_json_);
    }
    return {};
  };
  auto host = open(std::move(options));
  REQUIRE(install(host, space.path()).has_value());

  auto const start = [&](std::string input, std::string key) {
    auto run = rt::start_bundle_run(
        host, rt::bundle_start{.name_ = "blank", .input_json_ = std::move(input), .principal_ = "local", .request_key_ = key});
    INFO((run ? std::string_view{} : run.error().message()));
    REQUIRE(run.has_value());
    return run->id_;
  };
  auto const first  = start(R"({"work":"/a \"q\"","tool":"/bin/one"})", "first");
  auto const second = start(R"({"work":"/b","tool":"/bin/two"})", "second");

  CHECK(held_by(host, first) ==
        std::vector{grant("clock"), grant("kv.lookup", R"({"root":"/a \"q\"","allow":["a","/bin/one"]})")});
  CHECK(held_by(host, second) == std::vector{grant("clock"), grant("kv.lookup", R"({"root":"/b","allow":["a","/bin/two"]})")});
  // The host's policy judges what the run will hold, not the blanks.
  CHECK(std::ranges::contains(*seen, std::string{R"({"root":"/b","allow":["a","/bin/two"]})"}));
  CHECK_FALSE(std::ranges::any_of(*seen, [](std::string const& limits) { return limits.contains("from_input"); }));
  // The installed bundle keeps its blanks.
  auto const bundle = host.bundles().find("blank", 1);
  REQUIRE((bundle.has_value() && bundle->has_value()));
  CHECK(std::ranges::any_of((**bundle).identity_.grants_,
                            [](st::capability_grant const& need) { return need.limits_json_.contains("from_input"); }));

  // A repeated request returns its run.
  CHECK(start(R"({"work":"/a \"q\"","tool":"/bin/one"})", "first") == first);
  CHECK(rows(host, "SELECT count(*) FROM workflow_runs") == std::vector<std::string>{"2"});
}

TEST_CASE("a child holds what its parent's blanks were filled with", "[runtime][grant][blanks][children]") {
  workspace space;
  space.write("leaf/bundle.json", manifest("leaf", "lua-5.5-v12", ""));
  space.write("leaf/main.lua", "workflow.complete('{}')");
  space.write("tree/bundle.json", blanked("tree", R"(["leaf@1"])"));
  space.write("tree/main.lua", "workflow.child('one', 'leaf', '{}')\nworkflow.complete('{}')");
  auto host = open();
  REQUIRE(install(host, space.path()).has_value());
  auto run = rt::start_bundle_run(
      host, rt::bundle_start{
                .name_ = "tree", .input_json_ = R"({"work":"/w","tool":"/t"})", .principal_ = "local", .request_key_ = "tree"});
  REQUIRE(run.has_value());
  REQUIRE(host.run_until_settled(run->id_, std::chrono::seconds{20}).has_value());
  CHECK(rows(host, std::format("SELECT g.limits_json FROM workflow_runs AS r JOIN run_capability_grants AS g ON g.run_id = r.id "
                               "WHERE r.parent_run_id = '{}' AND g.capability = 'kv.lookup'",
                               run->id_)) == std::vector<std::string>{R"({"root":"/w","allow":["a","/t"]})"});
}

TEST_CASE("a child that needs what it is not given is refused at its start", "[runtime][grant][children]") {
  workspace space;
  // `asks` needs two capabilities; `plain` states none and lives on what it is given.
  space.write("asks/bundle.json", manifest("asks", "lua-5.5-v12", R"([{"capability":"clock"},{"capability":"kv.lookup"}])"));
  space.write("asks/main.lua", "workflow.complete('{}')");
  space.write("leaf/bundle.json", manifest("leaf", "lua-5.5-v12", ""));
  space.write("leaf/main.lua", "workflow.complete('{}')");
  auto const parent = [&](std::string name, std::string_view needs, std::string_view source) {
    space.write(name + "/bundle.json", centurion::engine::testing::manifest_text(
                                           {.name_ = name, .needs_ = needs, .children_ = R"(["asks@1","leaf@1"])"}));
    space.write(name + "/main.lua", source);
  };
  // The parent holds only the clock: an attached and a detached child are both refused.
  parent("short", R"([{"capability":"clock"}])", R"lua(
local group = workflow.children("group", { workflow = "asks", on_failure = "collect_all",
  items = { { key = "a", input = "{}" }, { key = "plain", input = "{}", workflow = "leaf" } } })
local detached, why = workflow.start("later", "asks", "{}")
workflow.complete(json.encode({ succeeded = group.succeeded, error = json.decode(group.failures[1].error),
  detached = tostring(detached == nil), why = json.decode(why) }))
)lua");
  // The parent holds both, and an item leaves one out.
  parent("narrowed", R"([{"capability":"clock"},{"capability":"kv.lookup"}])", R"lua(
local group = workflow.children("group", { workflow = "asks", on_failure = "collect_all",
  items = { { key = "all", input = "{}" }, { key = "part", input = "{}", grants = { "clock" } },
            { key = "unheld", input = "{}", grants = { "process.exec" } } } })
local detached, why = workflow.start("later", "asks", "{}", { grants = { "kv.lookup" } })
workflow.complete(json.encode({ succeeded = group.succeeded, part = json.decode(group.failures[1].error).code,
  unheld = json.decode(group.failures[2].error).code, why = json.decode(why).message }))
)lua");
  auto host = open();
  REQUIRE(install(host, space.path()).has_value());
  auto const settle = [&](std::string name) {
    auto run = rt::start_bundle_run(host, rt::bundle_start{.name_ = name, .principal_ = "local", .request_key_ = name});
    REQUIRE(run.has_value());
    auto settled = host.run_until_settled(run->id_, std::chrono::seconds{20});
    REQUIRE((settled.has_value() && settled->run_.has_value()));
    INFO(settled->run_->error_json_.value_or(""));
    REQUIRE(settled->run_->status_ == st::run_status::completed);
    return settled->run_->result_json_.value_or("");
  };

  auto const message = std::string{"asks@1 needs kv.lookup, which its parent does not give it"};
  auto const short_  = settle("short");
  INFO(short_);
  CHECK(short_.contains(R"("code":"child_needs")"));
  CHECK(short_.contains(message));
  CHECK(short_.contains(R"("detached":"true")"));
  CHECK(short_.contains(R"("succeeded":1)"));

  auto const narrowed = settle("narrowed");
  INFO(narrowed);
  CHECK(
      narrowed ==
      R"({"part":"child_needs","succeeded":1,"unheld":"capability_not_granted","why":"asks@1 needs clock, which its parent does not give it"})");
  // A refused child has no run: two parents, one plain child and one child that is given what it needs.
  CHECK(rows(host, "SELECT count(*) FROM workflow_runs") == std::vector<std::string>{"4"});
}

TEST_CASE("a run started by a run never holds more than its starter, blanks and wider needs included",
          "[runtime][grant][blanks][children]") {
  workspace  space;
  auto const bundle = [&](std::string name, std::string_view needs, std::string_view source, std::string_view required = "{}",
                          std::string_view children = "[]") {
    space.write(name + "/bundle.json", centurion::engine::testing::manifest_text(
                                           {.name_ = name, .required_ = required, .needs_ = needs, .children_ = children}));
    space.write(name + "/main.lua", source);
  };
  auto const done = std::string_view{"workflow.complete('{}')"};
  // Started detached, each asks for more than its starter holds: by a blank, by a fixed limit and by another capability.
  bundle("blank", R"([{"capability":"kv.lookup","limits":{"root":{"from_input":"work"}}}])", done, R"({"work":"string"})");
  bundle("wider", R"([{"capability":"kv.lookup","limits":{"root":"/"}}])", done);
  bundle("more", R"([{"capability":"kv.lookup"},{"capability":"process.exec"}])", done);
  bundle("starter", R"([{"capability":"kv.lookup","limits":{"root":{"from_input":"work"}}}])", R"lua(
workflow.start("blank", "blank", [[{"work":"/"}]])
workflow.start("wider", "wider", "{}")
local more, why = workflow.start("more", "more", "{}")
local named, unheld = workflow.start("named", "wider", "{}", { grants = { "process.exec" } })
workflow.complete(json.encode({ more = json.decode(why).code, named = json.decode(unheld).code }))
)lua",
         R"({"work":"string"})", R"(["blank@1","wider@1","more@1"])");
  auto host = open();
  REQUIRE(install(host, space.path()).has_value());
  auto run = rt::start_bundle_run(
      host, rt::bundle_start{.name_ = "starter", .input_json_ = R"({"work":"/w"})", .principal_ = "local", .request_key_ = "s"});
  INFO((run ? std::string_view{} : run.error().message()));
  REQUIRE(run.has_value());
  auto settled = host.run_until_settled(run->id_, std::chrono::seconds{20});
  REQUIRE((settled.has_value() && settled->run_.has_value()));
  CHECK(settled->run_->result_json_ == R"({"more":"child_needs","named":"capability_not_granted"})");
  REQUIRE(host.drain().has_value());
  CHECK(rows(host, "SELECT count(*) FROM workflow_runs") == std::vector<std::string>{"3"});
  CHECK(rows(host, "SELECT DISTINCT capability || ' ' || limits_json FROM run_capability_grants") ==
        std::vector<std::string>{R"(kv.lookup {"root":"/w"})"});
}

TEST_CASE("a blank takes a list of strings from the input, within its bounds", "[runtime][grant][blanks]") {
  auto const space = workspace{};
  space.write("listed/bundle.json",
              centurion::engine::testing::manifest_text(
                  {.name_     = "listed",
                   .required_ = R"({"programs":"array"})",
                   .needs_    = R"([{"capability":"kv.lookup","limits":{"programs":{"from_input":"programs"}}}])"}));
  space.write("listed/main.lua", "workflow.complete('{}')");
  auto seen             = std::make_shared<std::vector<std::string>>();
  auto options          = rt::runtime_options{};
  options.grant_policy_ = [seen](std::string_view,
                                 std::span<st::capability_grant const> requested) -> std::expected<void, std::string> {
    for (auto const& one : requested) {
      seen->push_back(one.limits_json_);
    }
    return {};
  };
  auto host = open(std::move(options));
  REQUIRE(install(host, space.path()).has_value());

  auto next  = 0;
  auto start = [&](std::string input) {
    return rt::start_bundle_run(host, rt::bundle_start{.name_        = "listed",
                                                       .input_json_  = std::move(input),
                                                       .principal_   = "local",
                                                       .request_key_ = std::format("k{}", next++)});
  };
  auto const listed = [](std::size_t count, std::size_t length = 1) {
    auto text = std::string{R"({"programs":[)"};
    for (std::size_t index = 0; index < count; ++index) {
      text += std::format(R"({}"{}")", index == 0 ? "" : ",", std::string(length, 'p'));
    }
    return text + "]}";
  };

  auto const run = start(R"({"programs":["/bin/sh","a \"b\""]})");
  INFO((run ? std::string_view{} : run.error().message()));
  REQUIRE(run.has_value());
  auto const expected = std::string{R"({"programs":["/bin/sh","a \"b\""]})"};
  CHECK(host.workflows().grants(run->id_).value() == std::vector{grant("kv.lookup", expected)});
  CHECK(*seen == std::vector{expected});

  CHECK(start(listed(64)).has_value());
  CHECK(start(listed(1, 4096)).has_value());
  for (auto const& input : {listed(0), listed(65), listed(1, 4097), std::string{R"({"programs":[""]})"},
                            std::string{R"({"programs":["a",1]})"}, std::string{R"({"programs":[["a"]]})"}}) {
    auto const refused = start(input);
    INFO(input.substr(0, 80));
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().message().find("programs has to hold 1 to 64 strings, each of 1 to 4096 bytes") !=
          std::string_view::npos);
  }
}
