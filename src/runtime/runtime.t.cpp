// Verifies the runtime composition: bundle manifests and installation, input-contract admission,
// script runs, startup recovery, running to settlement and read-only replay.
#include <catch2/catch_test_macros.hpp>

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
              std::format("centurion-runtime-{}", std::chrono::steady_clock::now().time_since_epoch().count())) {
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
  [[nodiscard]] auto options() const -> rt::runtime_options {
    return rt::runtime_options{.database_      = st::options{.path_ = _path / "engine.db"},
                               .poll_interval_ = std::chrono::milliseconds{10}};
  }
  auto write(std::filesystem::path const& relative, std::string_view text) const -> void {
    std::filesystem::create_directories((_path / relative).parent_path());
    std::ofstream(_path / relative, std::ios::binary) << text;
  }
};

constexpr std::string_view echo_manifest =
    R"({"schema_version":1,"name":"echo","version":1,"entry":"main.lua","lua_version":"5.5",)"
    R"("engine_version":"lua-5.5-v2","input_contract":{"schema_version":1,"additional_properties":false,)"
    R"("required":{"who":"string"}},"authorized_principals":["local"]})";

constexpr std::string_view echo_source = "return workflow.complete(workflow.input())\n";

auto open(workspace const& space) -> rt::runtime {
  auto opened = rt::runtime::open(space.options());
  REQUIRE(opened.has_value());
  return std::move(*opened);
}

auto install_echo(workspace const& space, rt::runtime& host) -> void {
  space.write("bundles/echo/bundle.json", echo_manifest);
  space.write("bundles/echo/main.lua", echo_source);
  auto installed =
      rt::install_bundles(host.bundles(), space.path() / "bundles", [&host] { return host.new_identifier(); }, rt::utc_now());
  REQUIRE(installed.has_value());
  REQUIRE(installed->size() == 1);
}

} // namespace

TEST_CASE("bundle manifests are a closed schema", "[runtime][bundle]") {
  auto parsed = rt::parse_bundle_manifest(echo_manifest);
  REQUIRE(parsed.has_value());
  CHECK(parsed->name_ == "echo");
  CHECK(parsed->version_ == 1);
  CHECK(parsed->authorized_principals_ == std::vector<std::string>{"local"});
  CHECK(parsed->input_contract_json_.find(' ') == std::string::npos);

  auto misspelled = rt::parse_bundle_manifest(R"({"schema_version":1,"name":"a","version":1,"entry":"m.lua","lua_version":"5.5",)"
                                              R"("engine_version":"lua-5.5-v2","input_contract":{},"authorised_principals":[]})");
  REQUIRE_FALSE(misspelled.has_value());
  CHECK(misspelled.error().code() == rt::error_code::invalid);
  CHECK(misspelled.error().message().find("authorised_principals") != std::string_view::npos);

  auto missing = rt::parse_bundle_manifest(R"({"schema_version":1,"name":"a"})");
  REQUIRE_FALSE(missing.has_value());
  CHECK(missing.error().message().find("version, entry") != std::string_view::npos);

  CHECK_FALSE(rt::parse_bundle_manifest(R"({"schema_version":2})").has_value());
  CHECK_FALSE(rt::parse_bundle_manifest("[]").has_value());
}

TEST_CASE("a bundle's entry must stay inside its directory", "[runtime][bundle]") {
  workspace space;
  auto      manifest = std::string{echo_manifest};
  manifest.replace(manifest.find("main.lua"), 8, "../outside.lua");
  space.write("bundles/escape/bundle.json", manifest);
  space.write("bundles/outside.lua", echo_source);
  auto read = rt::read_bundle(space.path() / "bundles/escape");
  REQUIRE_FALSE(read.has_value());
  CHECK(read.error().message().find("outside the bundle directory") != std::string_view::npos);
}

TEST_CASE("installing is idempotent and refuses a changed bundle under the same version", "[runtime][bundle]") {
  workspace space;
  auto      host = open(space);
  install_echo(space, host);
  auto again = rt::install_bundles(
      host.bundles(), space.path() / "bundles/echo", [&host] { return host.new_identifier(); }, rt::utc_now());
  REQUIRE(again.has_value());
  CHECK(again->front().reinstalled_);

  space.write("bundles/echo/main.lua", "return workflow.complete('{}')\n");
  auto changed =
      rt::install_bundles(host.bundles(), space.path() / "bundles", [&host] { return host.new_identifier(); }, rt::utc_now());
  REQUIRE_FALSE(changed.has_value());
  CHECK(changed.error().message().find("bundle 'echo'") != std::string_view::npos);
}

TEST_CASE("bundle starts apply the input contract and record refusals", "[runtime][bundle]") {
  workspace space;
  auto      host = open(space);
  install_echo(space, host);

  auto const start = [&host](std::string input, std::string key, std::string principal = "local") {
    return rt::start_bundle_run(host, rt::bundle_start{.name_        = "echo",
                                                       .input_json_  = std::move(input),
                                                       .principal_   = std::move(principal),
                                                       .request_key_ = std::move(key)});
  };
  auto started = start(R"({"who":"a"})", "k1");
  REQUIRE(started.has_value());
  CHECK(started->input_json_ == R"({"who":"a"})");

  auto replayed = start(R"({"who":"a"})", "k1");
  REQUIRE(replayed.has_value());
  CHECK(replayed->id_ == started->id_);

  auto reused = start(R"({"who":"b"})", "k1");
  REQUIRE_FALSE(reused.has_value());
  CHECK(reused.error().code() == rt::error_code::conflict);

  for (auto const& [input, expected] : std::array{
           std::pair{std::string{"{}"}, std::string_view{"missing required field who"}},
           std::pair{std::string{R"({"who":1})"}, std::string_view{"must be a string"}},
           std::pair{std::string{R"({"who":"a","extra":true})"}, std::string_view{"not declared"}},
           std::pair{std::string{"[1]"}, std::string_view{"must be a JSON object"}},
       }) {
    auto refused = start(input, std::format("refused-{}", input));
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().code() == rt::error_code::refused);
    CHECK(refused.error().message().starts_with("invalid_argument\n"));
    CHECK(refused.error().message().find(expected) != std::string_view::npos);
  }

  auto stranger = start(R"({"who":"a"})", "k2", "someone-else");
  REQUIRE_FALSE(stranger.has_value());
  CHECK(stranger.error().message().starts_with("not_found\n"));

  REQUIRE(host.bundles().retire("echo", 1, rt::utc_now()).has_value());
  auto retired = rt::start_bundle_run(
      host, rt::bundle_start{
                .name_ = "echo", .version_ = 1, .input_json_ = R"({"who":"a"})", .principal_ = "local", .request_key_ = "k3"});
  REQUIRE_FALSE(retired.has_value());
  CHECK(retired.error().message().starts_with("not_found\n"));
}

TEST_CASE("a started runtime runs a bundle to completion and replays it", "[runtime]") {
  workspace space;
  auto      host = open(space);
  install_echo(space, host);
  auto run = rt::start_bundle_run(
      host, rt::bundle_start{.name_ = "echo", .input_json_ = R"({"who":"a"})", .principal_ = "local", .request_key_ = "k"});
  REQUIRE(run.has_value());
  REQUIRE(host.recover().has_value());
  REQUIRE(host.start().has_value());
  CHECK(host.running());
  auto settled = host.wait_until_settled(run->id_, std::chrono::seconds{20});
  REQUIRE(host.stop().has_value());
  CHECK_FALSE(host.running());
  REQUIRE(settled.has_value());
  CHECK(settled->status_ == st::run_status::completed);
  CHECK(settled->result_json_ == R"({"who":"a"})");

  auto consistent = host.replay(run->id_);
  REQUIRE(consistent.has_value());
  CHECK(consistent->verdict_ == centurion::engine::workflow::replay_verdict::consistent);

  auto diverged = host.replay(run->id_, std::string{R"(return workflow.complete('{"who":"b"}'))"});
  REQUIRE(diverged.has_value());
  CHECK(diverged->verdict_ == centurion::engine::workflow::replay_verdict::diverged);
}

TEST_CASE("script runs reuse their generated definition and wait on interactions", "[runtime][script]") {
  workspace                  space;
  auto                       host = open(space);
  constexpr std::string_view source =
      R"lua(return workflow.complete(workflow.interact("approve", [[{"version":1,"prompt":"Go?","type":"approval"}]])))lua";
  auto first =
      rt::start_script_run(host, rt::script_start{.source_ = std::string{source}, .name_ = "ask", .principal_ = "local"});
  auto second =
      rt::start_script_run(host, rt::script_start{.source_ = std::string{source}, .name_ = "ask", .principal_ = "local"});
  REQUIRE(first.has_value());
  REQUIRE(second.has_value());
  CHECK(first->definition_id_ == second->definition_id_);
  auto edited = rt::start_script_run(
      host, rt::script_start{.source_ = "return workflow.complete('{}')", .name_ = "ask", .principal_ = "local"});
  REQUIRE(edited.has_value());
  CHECK(edited->definition_id_ != first->definition_id_);

  REQUIRE(host.start().has_value());
  auto waiting = host.wait_until_settled(first->id_, std::chrono::seconds{20});
  REQUIRE(host.stop().has_value());
  REQUIRE(waiting.has_value());
  CHECK(waiting->status_ == st::run_status::waiting_user);
}

TEST_CASE("checking a script evaluates it once and stores nothing", "[runtime][script]") {
  workspace space;
  auto      host    = open(space);
  auto      checked = rt::check_script(host, "return workflow.complete(workflow.input())", "", R"({"a":1})");
  REQUIRE(checked.has_value());
  CHECK(checked->status_ == centurion::engine::workflow::evaluation_status::completed);
  CHECK(checked->result_json_ == R"({"a":1})");

  auto broken = rt::check_script(host, "this is not lua", "", "{}");
  REQUIRE(broken.has_value());
  CHECK(broken->status_ == centurion::engine::workflow::evaluation_status::failed);

  CHECK_FALSE(rt::check_script(host, "return 1", "lua-9-v9", "{}").has_value());
  auto runs = host.workflows().runs_page(std::nullopt, 10);
  REQUIRE(runs.has_value());
  CHECK(runs->empty());
}

TEST_CASE("recovery admits pending runs left by a previous process", "[runtime][recovery]") {
  workspace   space;
  std::string run_id;
  {
    auto host = open(space);
    auto run  = rt::start_script_run(
        host, rt::script_start{.source_ = "return workflow.complete('{}')", .name_ = "r", .principal_ = "local"});
    REQUIRE(run.has_value());
    CHECK(run->status_ == st::run_status::pending);
    run_id = run->id_;
  }
  auto host      = open(space);
  auto recovered = host.recover();
  REQUIRE(recovered.has_value());
  CHECK(recovered->scanned_ == 1);
  CHECK(recovered->admitted_ == 1);
  CHECK(recovered->runnable_ == 1);
  auto run = host.workflows().run(run_id);
  REQUIRE(run.has_value());
  REQUIRE(run->has_value());
  CHECK((**run).status_ == st::run_status::runnable);
}
