// Verifies Lua modules end to end (ADR-0029): a `lua-5.5-v10` bundle freezes its other `.lua` files as modules, a
// script run freezes the modules it is given, the host adds its own, the store keeps each source once, and a run
// requires them and replays.
#include <catch2/catch_test_macros.hpp>
#include <sqlite3.h>

import centurion.engine.crypto;
import centurion.engine.runtime;
import centurion.engine.store;
import centurion.engine.workflow;
import std;

namespace {

namespace rt = centurion::engine::runtime;
namespace st = centurion::engine::store;

class workspace {
  std::filesystem::path _path;

public:
  workspace()
      : _path(std::filesystem::temp_directory_path() /
              std::format("centurion-modules-{}", std::chrono::steady_clock::now().time_since_epoch().count())) {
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

auto manifest(std::string_view engine_version) -> std::string {
  return std::format(
      R"({{"schema_version":1,"name":"sum","version":1,"entry":"main.lua","lua_version":"5.5",)"
      R"("engine_version":"{}","input_contract":{{"schema_version":1,"additional_properties":true,"required":{{}}}},)"
      R"("authorized_principals":["local"]}})",
      engine_version);
}

constexpr std::string_view entry = R"lua(
local batch = require("lib.batch")
workflow.complete(json.encode({ total = batch.total({ 1, 2, 3 }) }))
)lua";

constexpr std::string_view batch = R"lua(
local M = {}
function M.total(items) local sum = 0 for _, n in ipairs(items) do sum = sum + n end return sum end
return M
)lua";

auto open(rt::runtime_options options = {}) -> rt::runtime {
  options.database_ = st::options{.path_ = ":memory:"};
  auto opened       = rt::runtime::open(std::move(options));
  REQUIRE(opened.has_value());
  return std::move(*opened);
}

auto install(rt::runtime& host, std::filesystem::path const& directory)
    -> std::expected<std::vector<rt::installed_bundle_report>, rt::error> {
  return rt::install_bundles(
      host.bundles(), directory, [&host] { return host.new_identifier(); }, rt::utc_now(), host.lua_modules());
}

auto module(std::string name, std::string source) -> st::definition_module {
  auto digest = centurion::engine::crypto::sha256_hex(source);
  return {.name_ = std::move(name), .source_sha256_ = std::move(digest), .source_ = std::move(source)};
}

auto settle(rt::runtime& host, std::string const& run_id) -> st::workflow_run {
  auto settled = host.run_until_settled(run_id, std::chrono::seconds{20});
  REQUIRE(settled.has_value());
  REQUIRE(settled->run_.has_value());
  return *settled->run_;
}

auto count(rt::runtime& host, std::string_view sql) -> std::int64_t {
  sqlite3_stmt* query = nullptr;
  REQUIRE(sqlite3_prepare_v2(host.database().native_handle(), std::string{sql}.c_str(), -1, &query, nullptr) == SQLITE_OK);
  REQUIRE(sqlite3_step(query) == SQLITE_ROW);
  auto const value = sqlite3_column_int64(query, 0);
  sqlite3_finalize(query);
  return value;
}

auto names(std::vector<st::definition_module> const& modules) -> std::vector<std::string> {
  auto out = std::vector<std::string>{};
  for (auto const& module : modules) {
    out.push_back(module.name_);
  }
  return out;
}

} // namespace

TEST_CASE("a lua-5.5-v10 bundle freezes its other Lua files as modules, runs and replays (ADR-0029)",
          "[runtime][bundle][modules]") {
  workspace space;
  space.write("sum/bundle.json", manifest("lua-5.5-v10"));
  space.write("sum/main.lua", entry);
  space.write("sum/lib/batch.lua", batch);
  space.write("sum/notes.txt", "not Lua, so not a module");
  auto host      = open();
  auto installed = install(host, space.path() / "sum");
  REQUIRE(installed.has_value());

  auto run = rt::start_bundle_run(host, rt::bundle_start{.name_ = "sum", .principal_ = "local", .request_key_ = "one"});
  INFO((run.has_value() ? std::string{} : std::string{run.error().message()}));
  REQUIRE(run.has_value());
  auto const definition = host.workflows().definition(run->definition_id_);
  REQUIRE(definition.has_value());
  REQUIRE(definition->has_value());
  CHECK(names((*definition)->modules_) == std::vector<std::string>{"lib.batch"});
  CHECK((*definition)->modules_.front().source_ == batch);

  auto const settled = settle(host, run->id_);
  INFO(settled.error_json_.value_or(""));
  CHECK(settled.status_ == st::run_status::completed);
  CHECK(settled.result_json_ == R"({"total":6})");
  auto const replayed = host.replay(run->id_);
  REQUIRE(replayed.has_value());
  CHECK(replayed->verdict_ == centurion::engine::workflow::replay_verdict::consistent);

  // Installing again is idempotent; a changed module under the same version is refused, like a changed entry.
  auto again = install(host, space.path() / "sum");
  REQUIRE(again.has_value());
  CHECK(again->front().reinstalled_);
  space.write("sum/lib/batch.lua", "return { total = function() return 0 end }");
  auto changed = install(host, space.path() / "sum");
  REQUIRE_FALSE(changed.has_value());
  CHECK(changed.error().message().find("bundle 'sum'") != std::string_view::npos);
}

TEST_CASE("a bundle before lua-5.5-v10 keeps its other Lua files out of its definition (ADR-0029)",
          "[runtime][bundle][modules]") {
  workspace space;
  space.write("sum/bundle.json", manifest("lua-5.5-v9"));
  space.write("sum/main.lua", "workflow.complete('{}')");
  space.write("sum/Not A Module.lua", "return 1");
  auto host = open();
  REQUIRE(install(host, space.path() / "sum").has_value());
  auto run = rt::start_bundle_run(host, rt::bundle_start{.name_ = "sum", .principal_ = "local", .request_key_ = "one"});
  INFO((run.has_value() ? std::string{} : std::string{run.error().message()}));
  REQUIRE(run.has_value());
  auto const definition = host.workflows().definition(run->definition_id_);
  REQUIRE(definition.has_value());
  REQUIRE(definition->has_value());
  CHECK((*definition)->modules_.empty());
  CHECK(count(host, "select count(*) from workflow_definition_modules") == 0);
}

TEST_CASE("a Lua file that can't be named as a module refuses the bundle (ADR-0029)", "[runtime][bundle][modules]") {
  workspace space;
  space.write("sum/bundle.json", manifest("lua-5.5-v10"));
  space.write("sum/main.lua", entry);
  space.write("sum/lib/Bad-Name.lua", batch);
  auto read = rt::read_bundle(space.path() / "sum");
  REQUIRE_FALSE(read.has_value());
  CHECK(read.error().code() == rt::error_code::invalid);
  CHECK(read.error().message().find("can't be a module") != std::string_view::npos);
}

TEST_CASE("module names and the versions that load them (ADR-0029)", "[runtime][modules]") {
  CHECK(rt::valid_module_name("lib.batch_2"));
  CHECK_FALSE(rt::valid_module_name(""));
  CHECK_FALSE(rt::valid_module_name("Lib"));
  CHECK_FALSE(rt::valid_module_name("a-b"));
  CHECK_FALSE(rt::valid_module_name(std::string(129, 'a')));
  CHECK(rt::loads_modules("lua-5.5-v10"));
  CHECK(rt::loads_modules("lua-5.5-v11"));
  CHECK_FALSE(rt::loads_modules("lua-5.5-v9"));
  CHECK_FALSE(rt::loads_modules("lua-5.5-v1"));
  CHECK_FALSE(rt::loads_modules("lua-5.5"));
}

TEST_CASE("script runs freeze their modules and reuse a definition only when the modules match (ADR-0029)",
          "[runtime][script][modules]") {
  auto       host  = open();
  auto const start = [&host](std::vector<st::definition_module> modules) {
    auto run = rt::start_script_run(host, rt::script_start{.source_         = std::string{entry},
                                                           .name_           = "sum",
                                                           .engine_version_ = "lua-5.5-v10",
                                                           .principal_      = "local",
                                                           .modules_        = std::move(modules)});
    REQUIRE(run.has_value());
    return *run;
  };
  auto const first  = start({module("lib.batch", std::string{batch})});
  auto const second = start({module("lib.batch", std::string{batch})});
  CHECK(second.definition_id_ == first.definition_id_);
  auto const edited = start({module("lib.batch", "return { total = function() return 0 end }")});
  CHECK(edited.definition_id_ != first.definition_id_);

  auto const settled = settle(host, first.id_);
  INFO(settled.error_json_.value_or(""));
  CHECK(settled.result_json_ == R"({"total":6})");
  CHECK(settle(host, edited.id_).result_json_ == R"({"total":0})");

  // One stored source per digest, however many definitions name it.
  CHECK(count(host, "select count(*) from workflow_definition_modules") == 2);
  CHECK(count(host, "select count(*) from lua_module_sources") == 2);
  auto const third = start({module("lib.batch", std::string{batch}), module("extra", "return 1")});
  CHECK(third.definition_id_ != first.definition_id_);
  CHECK(count(host, "select count(*) from lua_module_sources") == 3);

  auto refused = rt::start_script_run(host, rt::script_start{.source_         = std::string{entry},
                                                             .name_           = "sum",
                                                             .engine_version_ = "lua-5.5-v9",
                                                             .principal_      = "local",
                                                             .modules_        = {module("lib.batch", std::string{batch})}});
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error().message().find("lua-5.5-v10") != std::string_view::npos);
}

TEST_CASE("host modules join every v10 definition, and a name can't be both (ADR-0029)", "[runtime][modules]") {
  auto host = open(rt::runtime_options{.lua_modules_ = {rt::lua_module{.name_ = "lib.batch", .source_ = std::string{batch}}}});
  auto run  = rt::start_script_run(
      host,
      rt::script_start{.source_ = std::string{entry}, .name_ = "sum", .engine_version_ = "lua-5.5-v10", .principal_ = "local"});
  REQUIRE(run.has_value());
  auto const settled = settle(host, run->id_);
  INFO(settled.error_json_.value_or(""));
  CHECK(settled.result_json_ == R"({"total":6})");

  auto checked = rt::check_script(host, entry, "lua-5.5-v10", "{}");
  REQUIRE(checked.has_value());
  CHECK(checked->status_ == centurion::engine::workflow::evaluation_status::completed);

  auto clash = rt::start_script_run(host, rt::script_start{.source_         = std::string{entry},
                                                           .name_           = "sum",
                                                           .engine_version_ = "lua-5.5-v10",
                                                           .principal_      = "local",
                                                           .modules_        = {module("lib.batch", "return {}")}});
  REQUIRE_FALSE(clash.has_value());
  CHECK(clash.error().message().find("both the workflow's own and a host module") != std::string_view::npos);

  // Before v10 the host's modules aren't added, so the definition is what it always was.
  auto older = rt::start_script_run(
      host, rt::script_start{
                .source_ = "workflow.complete('{}')", .name_ = "old", .engine_version_ = "lua-5.5-v9", .principal_ = "local"});
  REQUIRE(older.has_value());
  auto const definition = host.workflows().definition(older->definition_id_);
  REQUIRE(definition.has_value());
  REQUIRE(definition->has_value());
  CHECK((*definition)->modules_.empty());
}

TEST_CASE("a runtime refuses host modules with a bad name or a name twice (ADR-0029)", "[runtime][modules]") {
  auto const refused = [](std::vector<rt::lua_module> modules) {
    auto opened = rt::runtime::open(rt::runtime_options{.database_ = {.path_ = ":memory:"}, .lua_modules_ = std::move(modules)});
    REQUIRE_FALSE(opened.has_value());
    return std::string{opened.error().message()};
  };
  CHECK(refused({{.name_ = "Bad", .source_ = "return 1"}}).find("valid name") != std::string::npos);
  CHECK(refused({{.name_ = "util", .source_ = "return 1"}, {.name_ = "util", .source_ = "return 2"}}).find("twice") !=
        std::string::npos);
}

TEST_CASE("reading a modules directory leaves the script out and names files by path (ADR-0029)", "[runtime][modules]") {
  workspace space;
  space.write("lib/main.lua", entry);
  space.write("lib/lib/batch.lua", batch);
  space.write("lib/util.lua", "return 1");
  auto modules = rt::read_lua_modules(space.path() / "lib", space.path() / "lib/main.lua");
  REQUIRE(modules.has_value());
  CHECK(names(*modules) == std::vector<std::string>{"lib.batch", "util"});
  auto everything = rt::read_lua_modules(space.path() / "lib", std::nullopt);
  REQUIRE(everything.has_value());
  CHECK(names(*everything) == std::vector<std::string>{"lib.batch", "main", "util"});
  CHECK_FALSE(rt::read_lua_modules(space.path() / "missing", std::nullopt).has_value());
}
