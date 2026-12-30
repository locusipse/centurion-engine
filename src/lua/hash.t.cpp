// `hash.sha256`, from `lua-5.5-v15` and `lua-5.5-activity-v2`: SHA-256 as lowercase hexadecimal, the same in a
// workflow and in an activity, charged by the bytes it reads, and absent from every earlier surface.
#include <catch2/catch_test_macros.hpp>

import centurion.engine.async;
import centurion.engine.lua;
import centurion.engine.store;
import centurion.engine.workflow;
import std;

namespace {

namespace lua      = centurion::engine::lua;
namespace store    = centurion::engine::store;
namespace workflow = centurion::engine::workflow;

auto consume(workflow::evaluator evaluator, workflow::evaluation_context context,
             std::optional<workflow::evaluation_result>& result) -> centurion::engine::async::task<void> {
  result = co_await evaluator(std::move(context));
}

auto evaluate(std::string source, lua::host_api api = lua::host_api::durable_v15, lua::sandbox_limits limits = {})
    -> workflow::evaluation_result {
  auto evaluator =
      lua::make_evaluator(api, lua::contract_resolver{[](std::string_view) { return lua::contract_lookup{}; }}, limits);
  REQUIRE(evaluator.has_value());
  workflow::evaluation_context context{};
  context.definition_.source_ = std::move(source);
  context.run_.input_json_    = "{}";
  centurion::engine::async::manual_executor  executor;
  centurion::engine::async::task_scope       scope(executor);
  std::optional<workflow::evaluation_result> result;
  REQUIRE(scope.spawn(consume(*evaluator, std::move(context), result)));
  CHECK(scope.join().failures_.empty());
  REQUIRE(result.has_value());
  return std::move(*result);
}

auto activity(std::string source, std::string surface) -> lua::activity_outcome {
  auto const code   = store::lua_activity_code{.surface_ = std::move(surface), .source_ = std::move(source), .modules_ = {}};
  auto const bridge = lua::activity_bridge{};
  return lua::run_activity(code, "{}", bridge, lua::activity_limits{}, {});
}

// The published vectors: the empty string, "abc", the 448-bit message, and bytes with a NUL and a high bit.
constexpr auto vectors = R"lua(
assert(hash.sha256("") == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855")
assert(hash.sha256("abc") == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad")
assert(hash.sha256("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq")
       == "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1")
assert(hash.sha256("\0\255") == "06eb7d6a69ee19e5fbdf749018d3d2abfa04bcbd1365db312eb86dc7169389b8")
)lua";

} // namespace

TEST_CASE("hash.sha256 gives the published digests in a workflow and in an activity", "[lua][hash]") {
  CHECK(lua::engine_version(lua::host_api::durable_v15) == "lua-5.5-v15");
  auto const run = evaluate(std::string{vectors} + R"lua(workflow.complete("{}"))lua");
  INFO(run.error_json_.value_or(""));
  CHECK(run.status_ == workflow::evaluation_status::completed);

  CHECK(lua::serves_activity_surface("lua-5.5-activity-v2"));
  auto const step = activity(std::string{vectors} + "return {}", "lua-5.5-activity-v2");
  INFO(step.error_json_);
  CHECK(step.ending_ == lua::activity_ending::succeeded);
}

TEST_CASE("hash.sha256 takes a string only and is charged by its bytes", "[lua][hash]") {
  for (auto const* argument : {"1", "nil", "{}"}) {
    auto const run = evaluate(std::format(R"lua(assert(not pcall(hash.sha256, {})) workflow.complete("{{}}"))lua", argument));
    INFO(argument);
    CHECK(run.status_ == workflow::evaluation_status::completed);
  }
  // 200 hashes of 64 KiB are 800000 instructions' worth of bytes; 400 are past the budget of a million.
  auto const loop = [](int times) {
    return evaluate(std::format(R"lua(local text = string.rep("a", 65536)
for _ = 1, {} do hash.sha256(text) end
workflow.complete("{{}}"))lua",
                                times));
  };
  CHECK(loop(200).status_ == workflow::evaluation_status::completed);
  CHECK(loop(400).status_ == workflow::evaluation_status::failed);
}

TEST_CASE("an earlier surface has no hash", "[lua][hash]") {
  auto const run = evaluate(R"lua(assert(hash == nil) workflow.complete("{}"))lua", lua::host_api::durable_v13);
  CHECK(run.status_ == workflow::evaluation_status::completed);
  auto const step = activity("assert(hash == nil) return {}", "lua-5.5-activity-v1");
  CHECK(step.ending_ == lua::activity_ending::succeeded);
}

// `lua-5.5-v15` is `lua-5.5-v13` plus `hash`, and stays that: a surface defined later adds nothing to it.
TEST_CASE("the globals and the workflow members of lua-5.5-v15 are these", "[lua][hash][surface]") {
  auto const run = evaluate(R"lua(local function names(of)
  local found = json.array({})
  for name in pairs(of) do found[#found + 1] = name end
  table.sort(found)
  return found
end
workflow.complete(json.encode({ globals = names(_ENV), workflow = names(workflow), hash = names(hash) })))lua");
  INFO(run.error_json_.value_or(""));
  REQUIRE(run.status_ == workflow::evaluation_status::completed);
  auto const globals = std::string_view{
      R"("_VERSION","assert","error","getmetatable","hash","ipairs","json","math","next","pairs","pcall","rawequal",)"
      R"("rawget","rawlen","rawset","regex","require","select","setmetatable","string","table","tonumber",)"
      R"("tostring","type","utf8","workflow","xpcall")"};
  auto const members =
      std::string_view{R"("activity","child","child_result","children","complete","fail","has_slot","hold","input","interact",)"
                       R"("receive","release","sleep","sleep_until","slot","start","try_activity","try_slot")"};
  CHECK(run.result_json_.value_or("") ==
        std::format(R"({{"globals":[{}],"hash":["sha256"],"workflow":[{}]}})", globals, members));
}
