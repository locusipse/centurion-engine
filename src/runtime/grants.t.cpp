// Verifies capability grants through a whole runtime (ADR-0030): a script run holds the grants it asked for, a bundle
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

auto manifest(std::string_view name, std::string_view engine_version, std::string_view grants) -> std::string {
  return std::format(R"({{"schema_version":1,"name":"{}","version":1,"entry":"main.lua","lua_version":"5.5",)"
                     R"("engine_version":"{}","input_contract":{{"schema_version":1,"additional_properties":true,)"
                     R"("required":{{}}}},"authorized_principals":["local"]{}}})",
                     name, engine_version, grants.empty() ? std::string{} : std::format(R"(,"grants":{})", grants));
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

TEST_CASE("grants parse from the manifest shape, canonical and sorted (ADR-0030)", "[runtime][grant]") {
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

TEST_CASE("a script run holds the grants it was started with, and they never change (ADR-0030 §2)", "[runtime][grant]") {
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

TEST_CASE("a bundle's grants are frozen with it and granted to its runs (ADR-0030 §2)", "[runtime][grant][bundle]") {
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

TEST_CASE("the host's grant policy may refuse a start's grants (ADR-0030 §2)", "[runtime][grant][policy]") {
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

TEST_CASE("child and detached runs hold what their parent holds (ADR-0030 §2)", "[runtime][grant][children]") {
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

TEST_CASE("on lua-5.5-v11 a child and a started run may name the parent's grants they hold (ADR-0030 §2)",
          "[runtime][grant][children][v11]") {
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

TEST_CASE("before lua-5.5-v11 grants are ignored, and on it a malformed list is an error (ADR-0030 §2)",
          "[runtime][grant][children][v11]") {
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

TEST_CASE("named grants join a child group's digest only when present (ADR-0030 §2)", "[runtime][grant][children][v11]") {
  auto       items = std::vector{st::child_item_request{.item_key_      = "a",
                                                        .workflow_ref_  = "leaf",
                                                        .definition_id_ = std::nullopt,
                                                        .input_json_    = "{}",
                                                        .refusal_json_  = std::nullopt}};
  auto const plain = st::child_group_digest(items);
  // The digest ADR-0015 recorded before grants existed: SHA-256 of "a\nleaf\n<sha256 of {}>\n".
  CHECK(plain == "7a16b67a1038de7513be7644d970afcc4819fbfc80952dda0cc27bb3a07cfc76");
  items.front().grant_names_ = std::vector<std::string>{"clock"};
  auto const named           = st::child_group_digest(items);
  items.front().grant_names_ = std::vector<std::string>{};
  auto const none            = st::child_group_digest(items);
  CHECK(named != plain);
  CHECK(none != plain);
  CHECK(none != named);
}

TEST_CASE("a descendant run can drop its lineage's grants but not add or widen one (ADR-0030 §2)", "[runtime][grant][store]") {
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

TEST_CASE("a runtime serves one capability per name (ADR-0030 §1)", "[runtime][capability]") {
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
