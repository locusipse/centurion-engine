// What a failed workflow says: the Lua message with its file and line, or the limit it met, bounded, as UTF-8, and
// with nothing of the host in it.
#include <catch2/catch_test_macros.hpp>

import centurion.engine.async;
import centurion.engine.crypto;
import centurion.engine.json;
import centurion.engine.lua;
import centurion.engine.store;
import centurion.engine.workflow;
import std;

namespace {

namespace json     = centurion::engine::json;
namespace lua      = centurion::engine::lua;
namespace store    = centurion::engine::store;
namespace workflow = centurion::engine::workflow;

auto consume(workflow::evaluator evaluator, workflow::evaluation_context context,
             std::optional<workflow::evaluation_result>& result) -> centurion::engine::async::task<void> {
  result = co_await evaluator(std::move(context));
}

auto module(std::string name, std::string source) -> store::definition_module {
  auto digest = centurion::engine::crypto::sha256_hex(source);
  return {.name_ = std::move(name), .source_sha256_ = std::move(digest), .source_ = std::move(source)};
}

struct failure {
  std::string code_;
  std::string message_;
};

// Evaluates @p source, which has to fail, and reads what it says.
auto failed(std::string source, std::vector<store::definition_module> modules = {}, lua::sandbox_limits limits = {}) -> failure {
  auto evaluator =
      lua::make_evaluator(lua::host_api::durable_v10, [](std::string_view) { return lua::contract_lookup{}; }, limits);
  REQUIRE(evaluator.has_value());
  workflow::evaluation_context context{};
  context.definition_.source_  = std::move(source);
  context.definition_.modules_ = std::move(modules);
  context.run_.input_json_     = "{}";
  centurion::engine::async::manual_executor  executor;
  centurion::engine::async::task_scope       scope(executor);
  std::optional<workflow::evaluation_result> result;
  REQUIRE(scope.spawn(consume(*evaluator, std::move(context), result)));
  CHECK(scope.join().failures_.empty());
  REQUIRE(result.has_value());
  REQUIRE(result->status_ == workflow::evaluation_status::failed);
  REQUIRE(result->error_json_.has_value());
  auto const document = json::document::parse(*result->error_json_);
  REQUIRE(document.has_value());
  auto const text = [&document](std::string_view key) {
    return std::string{document->at_key(key).and_then([](json::value v) { return v.get<std::string_view>(); }).value_or("")};
  };
  return {.code_ = text("code"), .message_ = text("message")};
}

} // namespace

TEST_CASE("a failed workflow says the Lua message, the file and the line", "[lua][errors]") {
  auto const nil = failed("local answer\nreturn answer.field");
  CHECK(nil.code_ == "lua_runtime_error");
  CHECK(nil.message_.starts_with("workflow:2: attempt to index a nil value"));

  CHECK(failed("\n\nerror('the plan is empty')").message_ == "workflow:3: the plan is empty");
  CHECK(failed("\nerror('no position', 0)").message_ == "workflow:2: no position");

  auto const in_module = failed("local m = require('lib.rules')\nm.check()",
                                {module("lib.rules", "local M = {}\nfunction M.check()\n  error('bad unit')\nend\nreturn M")});
  CHECK(in_module.message_ == "lib.rules:3: bad unit");

  auto const syntax = failed("local a = 1\nlocal b = (");
  CHECK(syntax.code_ == "invalid_workflow_source");
  CHECK(syntax.message_.starts_with("workflow:2: "));

  auto const bad_module = failed("require('broken')", {module("broken", "(")});
  CHECK(bad_module.message_.find("module 'broken' does not load: broken:1:") != std::string::npos);
}

TEST_CASE("a raised value that is not text is named by its type, never shown by address", "[lua][errors]") {
  CHECK(failed("error({})").message_ == "workflow:1: the workflow raised a table");
  // Lua itself turns a raised nil into this text.
  CHECK(failed("\nerror()").message_ == "workflow:2: <no error object>");
  CHECK(failed("error(42)").message_ == "workflow:1: the workflow raised a number");
  CHECK(failed("error(setmetatable({}, {__tostring = function() return 'x' end}))").message_ ==
        "workflow:1: the workflow raised a table");
  for (auto const* source :
       {"error(print)", "error(tostring({}) .. tostring(error))", "error(string.format('%s %s', {}, workflow.complete))",
        "local t = {}\nt.a.b = 1", "local f = 1\nf()", "error(require)"}) {
    auto const said = failed(source);
    INFO(source << ": " << said.message_);
    CHECK(said.message_.find("0x") == std::string::npos);
    CHECK(said.message_.find('/') == std::string::npos);
  }
}

TEST_CASE("a failure's message is bounded and valid UTF-8", "[lua][errors]") {
  auto const large = failed("error(string.rep('x', 100000))");
  CHECK(large.message_.size() <= lua::activity_error_text_bytes);
  CHECK(large.message_.starts_with("workflow:1: xxx"));
  CHECK(large.message_.ends_with(" [cut]"));

  CHECK(failed("error('a\\xff\\xfeb', 0)").message_ == "workflow:1: a\xef\xbf\xbd\xef\xbf\xbd"
                                                       "b");
}

TEST_CASE("a failed workflow names the limit it met", "[lua][errors][limit]") {
  auto const runaway = failed("local n = 0\nwhile true do n = n + 1 end", {}, lua::sandbox_limits{.instructions_ = 5000});
  CHECK(runaway.code_ == "lua_runtime_error");
  CHECK(runaway.message_ == "workflow:2: the workflow reached its limit of 5000 instructions");

  auto const caught = failed("pcall(function() while true do end end)", {}, lua::sandbox_limits{.instructions_ = 5000});
  CHECK(caught.message_.ends_with("the workflow reached its limit of 5000 instructions"));

  auto const hungry = failed("local t = {}\nwhile true do t[#t + 1] = string.rep('x', 1024) .. #t end", {},
                             lua::sandbox_limits{.memory_bytes_ = 256U * 1024U, .instructions_ = 100'000'000});
  CHECK(hungry.code_ == "lua_memory_limit");
  CHECK(hungry.message_.ends_with("the workflow reached its memory limit of 262144 bytes"));
}

TEST_CASE("the other ways a workflow fails are told apart", "[lua][errors]") {
  auto const silent = failed("local a = 1");
  CHECK(silent.code_ == "workflow_incomplete");
  CHECK(silent.message_ == "the workflow ended without calling workflow.complete");
  auto const bad = failed("workflow.complete('not json')");
  CHECK(bad.code_ == "invalid_workflow_result");
  CHECK(bad.message_ == "the result given to workflow.complete is not JSON");
}
