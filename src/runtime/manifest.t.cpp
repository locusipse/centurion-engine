// Verifies the bundle manifest: its one form, what a start does with its options, that a result, a child and a start
// are held to it, and what happens to bundles and runs from before there were manifests.
#include <catch2/catch_test_macros.hpp>
#include <sqlite3.h>

import centurion.engine.runtime;
import centurion.engine.store;
import centurion.engine.workflow;
import std;

#include "manifest_testing.hpp"

namespace {

namespace rt = centurion::engine::runtime;
namespace st = centurion::engine::store;
namespace wf = centurion::engine::workflow;

using centurion::engine::testing::manifest_spec;
using centurion::engine::testing::manifest_text;

class workspace {
  std::filesystem::path _path;

public:
  workspace()
      : _path(std::filesystem::temp_directory_path() /
              std::format("centurion-manifest-{}", std::chrono::steady_clock::now().time_since_epoch().count())) {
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
  auto bundle(manifest_spec const& spec, std::string_view source) const -> std::filesystem::path {
    auto const directory = std::filesystem::path{"bundles"} / spec.name_;
    write(directory / "bundle.json", manifest_text(spec));
    write(directory / "main.lua", source);
    return _path / directory;
  }
};

auto open(std::string convert_command = {}) -> rt::runtime {
  auto opened = rt::runtime::open(
      rt::runtime_options{.database_ = st::options{.path_ = ":memory:"}, .convert_command_ = std::move(convert_command)});
  REQUIRE(opened.has_value());
  return std::move(*opened);
}

auto install(rt::runtime& host, std::filesystem::path const& directory) -> void {
  auto installed = rt::install_bundles(host.bundles(), directory, [&host] { return host.new_identifier(); }, rt::utc_now());
  INFO((installed ? std::string_view{} : installed.error().message()));
  REQUIRE(installed.has_value());
}

auto scalar(rt::runtime& host, std::string const& sql) -> std::string {
  sqlite3_stmt* query = nullptr;
  REQUIRE(sqlite3_prepare_v2(host.database().native_handle(), sql.c_str(), -1, &query, nullptr) == SQLITE_OK);
  auto out = std::string{};
  if (sqlite3_step(query) == SQLITE_ROW && sqlite3_column_type(query, 0) != SQLITE_NULL) {
    out = reinterpret_cast<char const*>(sqlite3_column_text(query, 0));
  }
  sqlite3_finalize(query);
  return out;
}

// Back to the schema before manifests and forward again: every installed bundle is then one without a manifest, and
// every run that has not ended is one from before them.
auto upgrade_from_before_manifests(rt::runtime& host) -> void {
  auto const migrations = st::engine_migrations();
  REQUIRE(migrations.has_value());
  // 0016 keeps slots and 0015 holds starts; under them, 0014 is the manifests.
  REQUIRE(migrations->revert(host.database()).value() == std::optional<std::int64_t>{16});
  REQUIRE(migrations->revert(host.database()).value() == std::optional<std::int64_t>{15});
  REQUIRE(migrations->revert(host.database()).value() == std::optional<std::int64_t>{14});
  REQUIRE(st::migrate(host.database()).has_value());
  CHECK(scalar(host, "SELECT count(*) FROM workflow_bundle_manifests") == "0");
}

// Installs what the directory holds as one installed before there were manifests is stored.
auto install_earlier(rt::runtime& host, std::filesystem::path const& directory) -> void {
  install(host, directory);
  upgrade_from_before_manifests(host);
}

auto start(rt::runtime& host, std::string name, std::string input = "{}", std::string key = {})
    -> std::expected<st::workflow_run, rt::error> {
  return rt::start_bundle_run(host, rt::bundle_start{.name_        = std::move(name),
                                                     .input_json_  = std::move(input),
                                                     .principal_   = "local",
                                                     .request_key_ = key.empty() ? host.new_identifier() : std::move(key)});
}

auto settle(rt::runtime& host, std::string const& run_id) -> st::workflow_run {
  auto settled = host.run_until_settled(run_id, std::chrono::seconds{20});
  REQUIRE((settled.has_value() && settled->run_.has_value()));
  return *settled->run_;
}

auto consistent(rt::runtime& host, std::string const& run_id) -> bool {
  auto report = host.replay(run_id);
  REQUIRE(report.has_value());
  INFO(report->detail_);
  return report->verdict_ == wf::replay_verdict::consistent;
}

auto contains(std::string_view text, std::string_view part) -> bool {
  return text.find(part) != std::string_view::npos;
}

// The manifest's text with one member taken out; the member is followed by another.
auto without(std::string text, std::string_view key, std::string_view next) -> std::string {
  auto const from = text.find(std::format("\"{}\":", key));
  auto const to   = next.empty() ? text.size() - 1 : text.find(std::format("\"{}\":", next));
  REQUIRE((from != std::string::npos && to != std::string::npos));
  text.erase(next.empty() ? from - 1 : from, next.empty() ? to - from + 1 : to - from);
  return text;
}

auto replaced(std::string text, std::string_view from, std::string_view to) -> std::string {
  auto const at = text.find(from);
  REQUIRE(at != std::string::npos);
  return text.replace(at, from.size(), to);
}

} // namespace

TEST_CASE("each field the manifest has gained is required, and a missing one is named", "[runtime][manifest]") {
  auto const whole = manifest_text({.name_ = "a"});
  REQUIRE(rt::parse_bundle_manifest(whole).has_value());
  auto const order = std::array<std::pair<std::string_view, std::string_view>, 11>{{{"purpose", "requires"},
                                                                                    {"requires", "output_contract"},
                                                                                    {"output_contract", "needs"},
                                                                                    {"needs", "pools"},
                                                                                    {"pools", "options"},
                                                                                    {"options", "steps"},
                                                                                    {"steps", "gates"},
                                                                                    {"gates", "children"},
                                                                                    {"children", "effects"},
                                                                                    {"effects", "slots"},
                                                                                    {"slots", ""}}};
  for (auto const& [field, next] : order) {
    auto const refused = rt::parse_bundle_manifest(without(whole, field, next));
    INFO(field);
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().message() == std::format("manifest is missing required key(s): {}", field));
  }
}

TEST_CASE("a manifest of the earlier form is refused with what it lacks and how to convert it", "[runtime][manifest]") {
  constexpr std::string_view earlier =
      R"({"schema_version":1,"name":"build","version":5,"entry":"main.lua","lua_version":"5.5",)"
      R"("engine_version":"lua-5.5-v12","input_contract":{"schema_version":1,"additional_properties":true,"required":{}},)"
      R"("authorized_principals":["local"],"pools":{"heavy":1},"grants":[{"capability":"clock"}]})";
  auto const with = rt::parse_bundle_manifest(earlier, "host workflow convert");
  REQUIRE_FALSE(with.has_value());
  CHECK(with.error().code() == rt::error_code::invalid);
  CHECK(with.error().message() ==
        "manifest_form\nbundle build@5 is in the earlier form. Missing: purpose, requires, output_contract, needs, options, "
        "steps, gates, children, effects, slots.\nConvert it with: host workflow convert <folder>");

  auto const without_command = rt::parse_bundle_manifest(earlier);
  REQUIRE_FALSE(without_command.has_value());
  CHECK(without_command.error().message().ends_with("\nConvert the bundle to schema_version 2, under a new version."));

  // Installing names the folder, and the code stays first.
  workspace space;
  space.write("old/bundle.json", earlier);
  space.write("old/main.lua", "workflow.complete('{}')");
  auto       host    = open("host workflow convert");
  auto const refused = rt::install_bundles(
      host.bundles(), space.path() / "old", [&host] { return host.new_identifier(); }, rt::utc_now(), {}, host.convert_command());
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error().message().starts_with("manifest_form\nbundle build@5 "));
  CHECK(refused.error().message().ends_with(
      std::format("\nConvert it with: host workflow convert {}", (space.path() / "old").string())));

  // A folder a shell would split is quoted, so the line can be pasted.
  space.write("it's old/bundle.json", earlier);
  space.write("it's old/main.lua", "workflow.complete('{}')");
  auto const quoted = rt::install_bundles(
      host.bundles(), space.path() / "it's old", [&host] { return host.new_identifier(); }, rt::utc_now(), {},
      host.convert_command());
  REQUIRE_FALSE(quoted.has_value());
  CHECK(quoted.error().message().ends_with(
      std::format("\nConvert it with: host workflow convert '{}/it'\\''s old'", space.path().string())));
}

TEST_CASE("a manifest's fields are checked for their form", "[runtime][manifest]") {
  auto const whole = manifest_text({.name_ = "a"});
  // Kinds are the author's words, contracts nest, and a slot's shapes are its own.
  auto full         = replaced(whole, R"("output_contract":{"required":{}})",
                               R"("output_contract":{"required":{"result":{"type":"object","fields":{)"
                               R"("required":{"state":"string"},"states":["done","waiting"]}},"logs":"array"}})");
  full              = replaced(full, R"("steps":[])",
                               R"("steps":[{"id":"plan","kind":"anything at all","repeats":"per unit"},)"
                               R"({"id":"ask","kind":"gate","gate":"begin"},{"id":"part","kind":"child","bundle":"b@1"}])");
  full              = replaced(full, R"("gates":[])", R"("gates":[{"name":"begin","kind":"approval","shows":["units"]}])");
  full              = replaced(full, R"("slots":[])", R"("slots":[{"name":"check","input":{"unit":"string"},"output":{}}])");
  full              = replaced(full, R"("options":{})",
                               R"("options":{"at_once":{"default":4,"min":1,"max":8},"mode":{"default":"a","values":["a","b"]},)"
                               R"("quick":{"default":false}})");
  full              = replaced(full, R"("children":[])", R"("children":["prefix/b@1","c@12"])");
  auto const parsed = rt::parse_bundle_manifest(full);
  INFO((parsed ? std::string_view{} : parsed.error().message()));
  CHECK(parsed.has_value());

  auto const wrong = std::vector<std::array<std::string_view, 3>>{
      {R"("purpose":"A test workflow.")", R"("purpose":"")", "purpose must be a string of 1 to 500 characters"},
      {R"("requires":[])", R"("requires":[""])", "requires must be an array of non-empty strings"},
      {R"("writes":[],)", "", "effects is missing writes"},
      {R"("never":[])", R"("never":[1])", "effects.never must be an array"},
      {R"("options":{})", R"("options":{"n":{"default":9,"min":1,"max":8}})", "the default must be from min to max"},
      {R"("options":{})", R"("options":{"n":{"default":1}})", "options.n is missing min"},
      {R"("options":{})", R"("options":{"n":{"default":"z","values":["a"]}})", "the default must be one of the values"},
      {R"("options":{})", R"("options":{"n":{"default":true,"min":0}})", "unknown key 'min'"},
      {R"("options":{})", R"("options":{"n":{"default":[]}})", "must be a number, a string or a boolean"},
      {R"("children":[])", R"("children":["b"])", "children must be an array of different name@version"},
      {R"("children":[])", R"("children":["b@0"])", "children must be"},
      {R"("children":[])", R"("children":["b@01"])", "children must be"},
      {R"("steps":[])", R"("steps":[{"id":"a"}])", "steps[0] is missing kind"},
      {R"("steps":[])", R"("steps":[{"id":"a","kind":"x"},{"id":"a","kind":"x"}])", "steps names a twice"},
      {R"("gates":[])", R"("gates":[{"name":"g","kind":"x"}])", "gates[0] is missing shows"},
      {R"("slots":[])", R"("slots":[{"name":"s","input":1,"output":{}}])", "slots[0].input must be an object"},
      {R"("output_contract":{"required":{}})", R"("output_contract":{"required":{},"states":["a"]})",
       "states needs the required field state"},
      {R"("output_contract":{"required":{}})", R"("output_contract":{"required":{"a":"text"}})",
       "output contract declares an unknown type for field a"},
      {R"("output_contract":{"required":{}})", R"("output_contract":{"required":{},"state":[]})", "unknown key 'state'"},
      {R"("required":{}})", R"("required":{},"states":["a"]})", "unknown key 'states'"},
      {R"("required":{}})", R"("required":{"options":"object"}})", "can't declare a field called options"},
      {R"("needs":[])", R"("grants":[])", "unknown manifest key 'grants'"},
      {R"("schema_version":2)", R"("schema_version":3)", "schema_version must be 2"},
  };
  for (auto const& [from, to, expected] : wrong) {
    auto const refused = rt::parse_bundle_manifest(replaced(whole, from, to));
    INFO(to << " -> " << (refused ? std::string_view{"accepted"} : refused.error().message()));
    REQUIRE_FALSE(refused.has_value());
    CHECK(contains(refused.error().message(), expected));
  }
}

TEST_CASE("a start's options are checked against their bounds and filled with their defaults", "[runtime][manifest][options]") {
  workspace space;
  auto      host = open();
  install(host, space.bundle({.name_       = "tuned",
                              .additional_ = false,
                              .options_ = R"({"at_once":{"default":4,"min":1,"max":8},"mode":{"default":"a","values":["a","b"]},)"
                                          R"("quick":{"default":false}})"},
                             "return workflow.complete(workflow.input())"));

  auto const plain = start(host, "tuned", "{}", "same");
  REQUIRE(plain.has_value());
  CHECK(plain->input_json_ == R"({"options":{"at_once":4,"mode":"a","quick":false}})");
  auto const done = settle(host, plain->id_);
  CHECK(done.result_json_ == plain->input_json_);
  CHECK(consistent(host, plain->id_));
  // The same request is the same run: its digest is of the input as sent.
  auto const again = start(host, "tuned", "{}", "same");
  REQUIRE(again.has_value());
  CHECK(again->id_ == plain->id_);

  auto const set = start(host, "tuned", R"({"options":{"quick":true,"at_once":8}})");
  REQUIRE(set.has_value());
  CHECK(set->input_json_ == R"({"options":{"at_once":8,"mode":"a","quick":true}})");

  for (auto const& [input, expected] : std::array<std::pair<std::string_view, std::string_view>, 7>{{
           {R"({"options":{"at_once":0}})", "option at_once must be a number from 1 to 8"},
           {R"({"options":{"at_once":9}})", "option at_once must be a number from 1 to 8"},
           {R"({"options":{"at_once":"2"}})", "option at_once must be a number from 1 to 8"},
           {R"({"options":{"mode":"c"}})", "option mode must be one of a, b"},
           {R"({"options":{"quick":1}})", "option quick must be a boolean"},
           {R"({"options":{"other":1}})", "option other is not declared by the bundle"},
           {R"({"options":[]})", "input field options must be an object"},
       }}) {
    auto const refused = start(host, "tuned", std::string{input});
    INFO(input);
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().message() == std::format("invalid_argument\n{}", expected));
  }
}

TEST_CASE("a result that breaks the output contract fails the run and says where", "[runtime][manifest][contract]") {
  workspace space;
  auto      host = open();
  install(host, space.bundle({.name_   = "answer",
                              .output_ = R"({"additional_properties":false,"required":{"result":{"type":"object","fields":)"
                                         R"({"required":{"state":"string"},"states":["done","waiting"]}}}})"},
                             "return workflow.complete(json.encode(json.decode(workflow.input()).give))"));

  auto const run = [&](std::string_view given) {
    auto const started = start(host, "answer", std::format(R"({{"give":{}}})", given));
    REQUIRE(started.has_value());
    auto const settled = settle(host, started->id_);
    CHECK(consistent(host, started->id_));
    return settled;
  };
  CHECK(run(R"({"result":{"state":"done","more":1}})").status_ == st::run_status::completed);
  for (auto const& [given, expected] : std::array<std::pair<std::string_view, std::string_view>, 5>{{
           {R"({"result":{"state":"gone"}})", "result field result.state must be one of the states done, waiting"},
           {R"({"result":{}})", "result is missing required field result.state"},
           {R"({"result":7})", "result field result must be an object"},
           {R"({"result":{"state":"done"},"extra":1})", "result field extra is not declared by the bundle"},
           {R"("text")", "the result must be a JSON object"},
       }}) {
    auto const failed = run(given);
    INFO(given << " -> " << failed.error_json_.value_or(""));
    CHECK(failed.status_ == st::run_status::failed);
    CHECK_FALSE(failed.result_json_.has_value());
    CHECK(contains(failed.error_json_.value_or(""), R"("code":"output_contract")"));
    CHECK(contains(failed.error_json_.value_or(""), expected));
  }
}

TEST_CASE("a parent starts only the children its manifest lists", "[runtime][manifest][children]") {
  workspace space;
  auto      host = open();
  install(host, space.bundle({.name_ = "listed"}, "return workflow.complete(workflow.input())"));
  install(host, space.bundle({.name_ = "other"}, "return workflow.complete('{}')"));
  install(host, space.bundle({.name_ = "parent", .children_ = R"(["listed@1"])"}, R"lua(
local group = workflow.children("group", { workflow = "listed", on_failure = "collect_all",
  items = { { key = "bare", input = "{}" }, { key = "versioned", input = "{}", workflow = "listed@1" },
            { key = "unlisted", input = "{}", workflow = "other" } } })
local detached, why = workflow.start("later", "other", "{}")
return workflow.complete(json.encode({ succeeded = group.succeeded, key = group.failures[1].key,
  code = json.decode(group.failures[1].error).code, started = tostring(detached == nil), why = json.decode(why).message })))lua"));
  auto const started = start(host, "parent");
  REQUIRE(started.has_value());
  auto const done = settle(host, started->id_);
  INFO(done.error_json_.value_or(""));
  CHECK(done.result_json_ == R"({"code":"child_not_listed","key":"unlisted","started":"true","succeeded":2,)"
                             R"("why":"the parent's manifest does not list other@1 in children; add it there"})");
  CHECK(consistent(host, started->id_));
}

TEST_CASE("a child named without a version is the one the parent lists", "[runtime][manifest][children]") {
  workspace  space;
  auto       host       = open();
  auto const version_of = [&](std::string_view version) {
    install(host, space.bundle({.name_ = "leaf", .version_ = version},
                               std::format("return workflow.complete('{{\"version\":{}}}')", version)));
  };
  constexpr auto source = R"lua(
local one = workflow.child("one", "leaf", "{}")
workflow.sleep("nap", 1)
local two = workflow.child("two", "leaf", "{}")
return workflow.complete(json.encode({ one = json.decode(one).version, two = json.decode(two).version })))lua";
  version_of("1");
  install(host, space.bundle({.name_ = "parent", .children_ = R"(["leaf@1"])"}, source));
  auto const open_run = start(host, "parent");
  REQUIRE(open_run.has_value());
  // A newer version is published while the parent's run is open, and before another starts.
  version_of("2");
  for (auto const& run : {*open_run, start(host, "parent").value()}) {
    auto const done = settle(host, run.id_);
    INFO(done.error_json_.value_or(""));
    CHECK(done.result_json_ == R"({"one":1,"two":1})");
    CHECK(consistent(host, run.id_));
  }

  // With two versions of the name listed, a bare name says neither.
  install(host, space.bundle({.name_ = "both", .children_ = R"(["leaf@1","leaf@2"])"}, R"lua(
local detached, why = workflow.start("later", "leaf", "{}")
local two = workflow.child("two", "leaf@2", "{}")
return workflow.complete(json.encode({ two = json.decode(two).version, code = json.decode(why).code,
  why = json.decode(why).message })))lua"));
  auto const both = start(host, "both");
  REQUIRE(both.has_value());
  auto const done = settle(host, both->id_);
  INFO(done.error_json_.value_or(""));
  CHECK(done.result_json_ == R"({"code":"child_ambiguous","two":2,)"
                             R"("why":"the parent's manifest lists more than one version of leaf in children; )"
                             R"(name one, such as leaf@1"})");
}

TEST_CASE("a bundle without its manifest is not installed", "[runtime][manifest]") {
  workspace  space;
  auto       host      = open();
  auto const directory = space.bundle({.name_ = "bare"}, "return workflow.complete('{}')");
  install(host, directory);
  auto manifest = rt::read_bundle(directory);
  REQUIRE(manifest.has_value());
  manifest->name_ = "other";
  manifest->manifest_json_.clear();
  auto const refused =
      rt::install_bundle(host.bundles(), std::move(*manifest), [&host] { return host.new_identifier(); }, rt::utc_now());
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error().code() == rt::error_code::invalid);
  CHECK(refused.error().message() == "the bundle has no manifest; install what read_bundle returns");
  CHECK(scalar(host, "SELECT count(*) FROM workflow_bundles") == "1");
}

TEST_CASE("an open run of an earlier bundle ends as it began", "[runtime][manifest][migration]") {
  workspace space;
  auto      host = open();
  install(host, space.bundle({.name_ = "leaf"}, "return workflow.complete(workflow.input())"));
  install(host, space.bundle({.name_ = "parent", .children_ = R"(["leaf@1"])"}, R"lua(
local answer = workflow.child("a", "leaf", [[{"options":"text"}]])
return workflow.complete(json.encode(json.decode(answer).options)))lua"));
  auto const pending = start(host, "parent");
  REQUIRE(pending.has_value());
  upgrade_from_before_manifests(host);
  // Its child had an input field of its own called `options`, and its result is no object.
  auto const finished = settle(host, pending->id_);
  INFO(finished.error_json_.value_or(""));
  CHECK(finished.result_json_ == R"("text")");
  CHECK(consistent(host, pending->id_));
}

TEST_CASE("reverting manifests leaves an unstarted child the input its parent gave", "[runtime][manifest][migration]") {
  workspace space;
  auto      host = open();
  install(host, space.bundle({.name_ = "leaf", .options_ = R"({"n":{"default":2,"min":1,"max":3}})"}, R"lua(
if json.decode(workflow.input()).nap then workflow.sleep("nap", 1500) end
return workflow.complete(workflow.input()))lua"));
  install(host, space.bundle({.name_ = "parent", .children_ = R"(["leaf@1"])"}, R"lua(
local group = workflow.children("g", { workflow = "leaf", concurrency = 1, on_failure = "collect_all",
  items = { { key = "a", input = [[{"nap":true}]] }, { key = "b", input = "{}" } } })
local status, body = workflow.child_result("g", "b")
return workflow.complete(body))lua"));
  auto const run = start(host, "parent");
  REQUIRE(run.has_value());
  REQUIRE(host.drain().has_value());
  CHECK(scalar(host, "SELECT status FROM workflow_child_items WHERE item_key = 'b'") == "waiting");
  upgrade_from_before_manifests(host);
  auto const done = settle(host, run->id_);
  INFO(done.error_json_.value_or(""));
  CHECK(done.result_json_ == "{}");
  CHECK(consistent(host, run->id_));
  CHECK(scalar(host, "SELECT count(*) FROM pragma_foreign_key_check") == "0");
}

TEST_CASE("a child's options are filled and bounded as a start's are", "[runtime][manifest][children][options]") {
  workspace space;
  auto      host = open();
  install(host, space.bundle({.name_ = "child", .options_ = R"({"n":{"default":2,"min":1,"max":3}})"},
                             "return workflow.complete(workflow.input())"));
  install(host, space.bundle({.name_ = "parent", .children_ = R"(["child@1"])"}, R"lua(
local group = workflow.children("group", { workflow = "child", on_failure = "collect_all",
  items = { { key = "out", input = [[{"options":{"n":4}}]] } } })
local one = workflow.child("one", "child", "{}")
workflow.start("later", "child", "{}")
return workflow.complete(json.encode({ one = json.decode(one).options.n, why = json.decode(group.failures[1].error).message })))lua"));
  auto const started = start(host, "parent");
  REQUIRE(started.has_value());
  auto const done = settle(host, started->id_);
  INFO(done.error_json_.value_or(""));
  CHECK(done.result_json_ == R"({"one":2,"why":"option n must be a number from 1 to 3"})");
  REQUIRE(host.drain().has_value());
  CHECK(scalar(host, "SELECT input_json FROM workflow_runs WHERE started_by_command_key = 'later'") == R"({"options":{"n":2}})");
  CHECK(consistent(host, started->id_));
}

TEST_CASE("a bundle from before manifests is refused at its start, and the refusal is not kept", "[runtime][manifest]") {
  workspace  space;
  auto       host      = open("host workflow convert");
  auto const directory = space.bundle({.name_ = "old"}, "return workflow.complete('{}')");
  install_earlier(host, directory);
  auto const refused = start(host, "old", "{}", "kept");
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error().code() == rt::error_code::refused);
  CHECK(refused.error().message() ==
        "manifest_form\nbundle old@1 is in the earlier form. Missing: purpose, requires, output_contract, needs, pools, "
        "options, steps, gates, children, effects, slots.\nConvert it with: host workflow convert <folder>");

  // The converted bundle is a new version; the same request then starts it.
  install(host, space.bundle({.name_ = "old", .version_ = "2"}, "return workflow.complete('{}')"));
  CHECK(start(host, "old", "{}", "kept").has_value());
}

TEST_CASE("an earlier child bundle is refused to a run of today", "[runtime][manifest][children]") {
  workspace space;
  auto      host = open();
  install_earlier(host, space.bundle({.name_ = "old"}, "return workflow.complete('{}')"));
  install(host, space.bundle({.name_ = "parent", .children_ = R"(["old@1"])"}, R"lua(
local group = workflow.children("group", { workflow = "old", on_failure = "collect_all", items = { { key = "a", input = "{}" } } })
return workflow.complete(group.failures[1].error))lua"));
  auto const started = start(host, "parent");
  REQUIRE(started.has_value());
  auto const done = settle(host, started->id_);
  CHECK(contains(done.result_json_.value_or(""), R"("code":"manifest_form")"));
  CHECK(contains(done.result_json_.value_or(""), "bundle old@1 is in the earlier form."));
}

TEST_CASE("a run that was open before manifests ends as it began, and a finished one still opens",
          "[runtime][manifest][migration]") {
  workspace space;
  auto      host = open();
  install(host, space.bundle({.name_ = "old"}, "return workflow.complete(json.encode({ ran = true }))"));
  auto const script = [&](std::string name) {
    return rt::start_script_run(host, rt::script_start{.source_         = R"lua(
local one = workflow.child("one", "old", "{}")
workflow.start("later", "old", "{}")
return workflow.complete(one))lua",
                                                       .name_           = std::move(name),
                                                       .engine_version_ = "lua-5.5-v12",
                                                       .principal_      = "local"});
  };
  auto const finished = start(host, "old");
  REQUIRE(finished.has_value());
  CHECK(settle(host, finished->id_).status_ == st::run_status::completed);
  auto const open_run = script("open");
  REQUIRE(open_run.has_value());

  upgrade_from_before_manifests(host);

  auto const done = settle(host, open_run->id_);
  INFO(done.error_json_.value_or(""));
  CHECK(done.result_json_ == R"({"ran":true})");
  REQUIRE(host.drain().has_value());
  CHECK(scalar(host, "SELECT status FROM workflow_runs WHERE started_by_command_key = 'later'") == "completed");

  CHECK(consistent(host, finished->id_));
  CHECK_FALSE(start(host, "old").has_value());
  auto const later = script("after");
  REQUIRE(later.has_value());
  CHECK(contains(settle(host, later->id_).error_json_.value_or(""), "manifest_form"));
}

TEST_CASE("a child that lacks a need is refused, unless its run was open before manifests",
          "[runtime][manifest][children][migration]") {
  for (auto const earlier : {false, true}) {
    workspace  space;
    auto       host         = open();
    auto const install_both = [&](std::string const& version) {
      auto const needs = R"([{"capability":"process.exec"}])";
      install(host, space.bundle({.name_ = "asks", .version_ = version, .needs_ = needs}, "return workflow.complete('{}')"));
    };
    install_both("1");
    install(host, space.bundle({.name_ = "parent", .children_ = R"(["asks@1"])"}, R"lua(
local group = workflow.children("g", { workflow = "asks", on_failure = "collect_all", items = { { key = "a", input = "{}" } } })
return workflow.complete(json.encode({ ran = group.succeeded }))
)lua"));
    auto const pending = start(host, "parent");
    REQUIRE(pending.has_value());
    if (earlier) {
      upgrade_from_before_manifests(host);
    }
    auto const done = settle(host, pending->id_);
    INFO("open before manifests: " << earlier);
    CHECK(done.result_json_ == (earlier ? R"({"ran":1})" : R"({"ran":0})"));
    // The exemption lets the child run; it gives it nothing its parent does not hold.
    CHECK(scalar(host, "SELECT count(*) FROM run_capability_grants") == "0");
    CHECK(consistent(host, pending->id_));
  }
}

TEST_CASE("a blank names a required string field of the input", "[runtime][manifest][blanks]") {
  auto const with = [](std::string_view limits) {
    auto const needs = std::format(R"([{{"capability":"clock"}},{{"capability":"kv.lookup","limits":{}}}])", limits);
    return manifest_text(
        {.name_     = "blank",
         .required_ = R"({"work":"string","units":"array","count":"number","more":{"type":"object","fields":{"required":{}}}})",
         .needs_    = needs});
  };
  for (auto const limits :
       {R"({"root":{"from_input":"work"}})", R"({"allow":["a",{"from_input":"work"}]})", R"({"programs":{"from_input":"units"}})",
        R"({"root":{"path":{"from_input":"work"},"root_run":true}})"}) {
    auto const parsed = rt::parse_bundle_manifest(with(limits));
    INFO((parsed ? std::string_view{} : parsed.error().message()));
    CHECK(parsed.has_value());
  }
  auto const refusals = std::array{
      std::pair{R"({"worktree":{"from_input":"project"}})",
                "needs[1].limits.worktree: from_input names project, which input_contract.required does not have"},
      std::pair{R"({"programs":[{"from_input":"units"}]})",
                "needs[1].limits.programs[0]: from_input names units, a list, which can't be an item of an array"},
      std::pair{R"({"a":{"b":{"from_input":"count"}}})",
                "needs[1].limits.a.b: from_input names count, a number; a blank takes a string or a list of strings"},
      std::pair{R"({"a":{"from_input":"more"}})",
                "needs[1].limits.a: from_input names more, an object; a blank takes a string or a list of strings"},
      std::pair{R"({"worktree":{"from_input":"work","or":"x"}})",
                "needs[1].limits.worktree: from_input takes one field name and no other member"},
      std::pair{R"({"worktree":{"from_input":["work"]}})",
                "needs[1].limits.worktree: from_input takes one field name and no other member"},
      std::pair{R"({"from_input":"work"})", "needs[1].limits: from_input stands for a value in the limits, not for the limits"},
  };
  for (auto const& [limits, message] : refusals) {
    auto const refused = rt::parse_bundle_manifest(with(limits));
    INFO(limits);
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().message() == message);
  }
}
