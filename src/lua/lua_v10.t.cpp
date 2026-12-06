// The `lua-5.5-v10` surface (ADR-0029): `require(name)` loads one of the definition's frozen modules. A module runs
// once per evaluation, in the workflow's sandbox and under its budget, and its return value is cached.
#include <catch2/catch_test_macros.hpp>

import centurion.engine.async;
import centurion.engine.crypto;
import centurion.engine.lua;
import centurion.engine.store;
import centurion.engine.workflow;
import std;

namespace {

namespace lua      = centurion::engine::lua;
namespace store    = centurion::engine::store;
namespace workflow = centurion::engine::workflow;

auto resolver() -> lua::contract_resolver {
  return [](std::string_view) { return lua::contract_lookup{}; };
}

auto consume(workflow::evaluator evaluator, workflow::evaluation_context context,
             std::optional<workflow::evaluation_result>& result) -> centurion::engine::async::task<void> {
  result = co_await evaluator(std::move(context));
}

auto module(std::string name, std::string source) -> store::definition_module {
  auto digest = centurion::engine::crypto::sha256_hex(source);
  return {.name_ = std::move(name), .source_sha256_ = std::move(digest), .source_ = std::move(source)};
}

auto evaluate(std::string source, std::vector<store::definition_module> modules, lua::host_api api = lua::host_api::durable_v10,
              lua::sandbox_limits limits = {}) -> workflow::evaluation_result {
  auto evaluator = lua::make_evaluator(api, resolver(), limits);
  REQUIRE(evaluator.has_value());
  workflow::evaluation_context context{};
  context.definition_.source_  = std::move(source);
  context.definition_.modules_ = std::move(modules);
  std::ranges::sort(context.definition_.modules_, {}, &store::definition_module::name_);
  context.run_.input_json_ = "{}";
  centurion::engine::async::manual_executor  executor;
  centurion::engine::async::task_scope       scope(executor);
  std::optional<workflow::evaluation_result> result;
  REQUIRE(scope.spawn(consume(*evaluator, std::move(context), result)));
  CHECK(scope.join().failures_.empty());
  REQUIRE(result.has_value());
  return std::move(*result);
}

// Requires @p name under `pcall` and completes with the error message, which ADR-0029 makes catchable.
auto caught(std::string_view name, std::vector<store::definition_module> modules) -> std::string {
  auto const result = evaluate(std::format(R"lua(
local ok, err = pcall(require, "{}")
workflow.complete(json.encode({{ ok = ok, err = tostring(err) }}))
)lua",
                                           name),
                               std::move(modules));
  REQUIRE(result.status_ == workflow::evaluation_status::completed);
  return result.result_json_.value_or("");
}

} // namespace

TEST_CASE("lua-5.5-v10 names its engine version", "[lua][v10]") {
  CHECK(lua::engine_version(lua::host_api::durable_v10) == "lua-5.5-v10");
}

TEST_CASE("require returns a module's value, and dotted names are flat keys (ADR-0029)", "[lua][v10][modules]") {
  auto const result = evaluate(R"lua(
local batch = require("lib.batch")
local util = require("util")
workflow.complete(json.encode({ size = batch.size(util.double(3)) }))
)lua",
                               {module("lib.batch", "return { size = function(n) return n + 1 end }"),
                                module("util", "local M = {} function M.double(n) return n * 2 end return M")});
  REQUIRE(result.status_ == workflow::evaluation_status::completed);
  CHECK(result.result_json_ == std::optional<std::string>{R"({"size":7})"});
}

TEST_CASE("a module runs once per evaluation, and one that returns nothing is true (ADR-0029)", "[lua][v10][modules]") {
  auto const result = evaluate(R"lua(
local counter = require("counter")
counter.n = counter.n + 1
local again = require("counter")
workflow.complete(json.encode({ n = again.n, same = counter == again, quiet = require("quiet") }))
)lua",
                               {module("counter", "return { n = 0 }"), module("quiet", "local unused = 1")});
  REQUIRE(result.status_ == workflow::evaluation_status::completed);
  CHECK(result.result_json_ == std::optional<std::string>{R"({"n":1,"quiet":true,"same":true})"});
}

TEST_CASE("a module may require another, and a cycle fails the evaluation (ADR-0029)", "[lua][v10][modules]") {
  auto const chained = evaluate(R"lua(workflow.complete(json.encode({ v = require("a").v })))lua",
                                {module("a", "return { v = require('b') + 1 }"), module("b", "return 41")});
  REQUIRE(chained.status_ == workflow::evaluation_status::completed);
  CHECK(chained.result_json_ == std::optional<std::string>{R"({"v":42})"});

  auto const cycle = caught("a", {module("a", "return require('b')"), module("b", "return require('a')")});
  CHECK(cycle.find(R"("ok":false)") != std::string::npos);
  CHECK(cycle.find("module 'a' is required while it is still loading (a require cycle)") != std::string::npos);

  auto const uncaught = evaluate(R"lua(require("a") workflow.complete("{}"))lua", {module("a", "return require('a')")});
  CHECK(uncaught.status_ == workflow::evaluation_status::failed);
}

TEST_CASE("require refuses a module the definition doesn't freeze, and reports one that doesn't load (ADR-0029)",
          "[lua][v10][modules]") {
  auto const unknown = caught("missing", {module("present", "return 1")});
  CHECK(unknown.find("module 'missing' is not in this workflow's definition") != std::string::npos);

  auto const broken = caught("broken", {module("broken", "return {")});
  CHECK(broken.find("module 'broken' does not load") != std::string::npos);

  auto const raising = caught("raising", {module("raising", "error('boom')")});
  CHECK(raising.find("boom") != std::string::npos);
}

TEST_CASE("a module that failed isn't cached: requiring it again fails again, not as a cycle (ADR-0029)", "[lua][v10][modules]") {
  auto const result = evaluate(R"lua(
local first_ok, first = pcall(require, "flaky")
local second_ok, second = pcall(require, "flaky")
workflow.complete(json.encode({ first = first_ok, second = second_ok, first_err = tostring(first), second_err = tostring(second) }))
)lua",
                               {module("flaky", "error('not today', 0)")});
  REQUIRE(result.status_ == workflow::evaluation_status::completed);
  CHECK(result.result_json_ ==
        std::optional<std::string>{R"({"first":false,"first_err":"not today","second":false,"second_err":"not today"})"});
}

TEST_CASE("a module can't load bytecode or escape the sandbox (ADR-0029)", "[lua][v10][modules]") {
  auto const escaped = evaluate(R"lua(workflow.complete(json.encode({ io = require("probe") })))lua",
                                {module("probe", "return io == nil and os == nil and load == nil and package == nil")});
  REQUIRE(escaped.status_ == workflow::evaluation_status::completed);
  CHECK(escaped.result_json_ == std::optional<std::string>{R"({"io":true})"});

  auto const binary = caught("bin", {module("bin", "\x1bLua")});
  CHECK(binary.find("module 'bin' does not load") != std::string::npos);
}

TEST_CASE("module code counts against the evaluation's instruction budget (ADR-0029)", "[lua][v10][modules]") {
  auto const spun = evaluate(R"lua(require("spin") workflow.complete("{}"))lua", {module("spin", "while true do end")},
                             lua::host_api::durable_v10, lua::sandbox_limits{.instructions_ = 100'000});
  REQUIRE(spun.status_ == workflow::evaluation_status::failed);
}

TEST_CASE("lua-5.5-v9 has no require, even with modules frozen (ADR-0029)", "[lua][v10][modules]") {
  auto const result = evaluate(R"lua(workflow.complete(json.encode({ absent = require == nil })))lua",
                               {module("util", "return 1")}, lua::host_api::durable_v9);
  REQUIRE(result.status_ == workflow::evaluation_status::completed);
  CHECK(result.result_json_ == std::optional<std::string>{R"({"absent":true})"});
}
