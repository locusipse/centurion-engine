// The `lua-5.5-v5` surface (ADR-0007): the standard-library subset, the frozen global environment, `json`, and the
// changed functions that keep the engine's boundaries, budget and memory limit out of a script's reach.
#include <catch2/catch_test_macros.hpp>

import centurion.engine.async;
import centurion.engine.lua;
import centurion.engine.store;
import centurion.engine.workflow;
import std;

namespace {

namespace lua      = centurion::engine::lua;
namespace workflow = centurion::engine::workflow;

// Resolves every contract as registered, authorized and pure, so a v5 script can reach an activity boundary.
auto permissive_resolver() -> lua::contract_resolver {
  return [](std::string_view) {
    return lua::contract_lookup{.registered_  = true,
                                .authorized_  = true,
                                .effect_      = centurion::engine::store::activity_effect::pure,
                                .contract_id_ = "019e0000-0000-7000-8000-0000000000c1"};
  };
}

auto consume(workflow::evaluator evaluator, workflow::evaluation_context context,
             std::optional<workflow::evaluation_result>& result) -> centurion::engine::async::task<void> {
  result = co_await evaluator(std::move(context));
}

auto evaluate_on(lua::host_api api, std::string source, lua::sandbox_limits limits = {}, std::string input_json = "{}")
    -> workflow::evaluation_result {
  auto evaluator = lua::make_evaluator(api, permissive_resolver(), limits);
  REQUIRE(evaluator.has_value());
  workflow::evaluation_context context{};
  context.definition_.source_ = std::move(source);
  context.run_.input_json_    = std::move(input_json);
  centurion::engine::async::manual_executor  executor;
  centurion::engine::async::task_scope       scope(executor);
  std::optional<workflow::evaluation_result> result;
  REQUIRE(scope.spawn(consume(*evaluator, std::move(context), result)));
  CHECK(scope.join().failures_.empty());
  REQUIRE(result.has_value());
  return std::move(*result);
}

auto evaluate_v5(std::string source, lua::sandbox_limits limits = {}, std::string input_json = "{}")
    -> workflow::evaluation_result {
  return evaluate_on(lua::host_api::durable_v5, std::move(source), limits, std::move(input_json));
}

// The result of a v5 script that completes, or a failure naming its status and error.
auto completed_with(workflow::evaluation_result const& result) -> std::string {
  if (result.status_ != workflow::evaluation_status::completed) {
    FAIL("the evaluation did not complete: " << result.error_json_.value_or("(no error)"));
  }
  return result.result_json_.value_or("");
}

auto failed_with(workflow::evaluation_result const& result, std::string_view code) -> bool {
  return result.status_ == workflow::evaluation_status::failed && result.error_json_ &&
         result.error_json_->contains(std::format(R"("code":"{}")", code));
}

} // namespace

TEST_CASE("lua-5.5-v5 is a distinct frozen engine version that requires a contract resolver", "[lua][v5][version]") {
  CHECK(lua::engine_version(lua::host_api::durable_v5) == "lua-5.5-v5");
  auto unresolved = lua::make_evaluator(lua::host_api::durable_v5);
  REQUIRE_FALSE(unresolved.has_value());
  CHECK(unresolved.error() == "the lua-5.5-v5 host surface requires a contract resolver");
}

TEST_CASE("the lua-5.5-v5 global environment is exactly the frozen list", "[lua][v5][surface]") {
  // Adding or removing a name is a new engine version, not an edit to this list (ADR-0007).
  auto expected = std::vector<std::string>{"_VERSION",
                                           "assert",
                                           "error",
                                           "getmetatable",
                                           "ipairs",
                                           "json.array",
                                           "json.decode",
                                           "json.encode",
                                           "json.null",
                                           "json.object",
                                           "math.abs",
                                           "math.ceil",
                                           "math.floor",
                                           "math.fmod",
                                           "math.huge",
                                           "math.max",
                                           "math.maxinteger",
                                           "math.min",
                                           "math.mininteger",
                                           "math.modf",
                                           "math.pi",
                                           "math.sqrt",
                                           "math.tointeger",
                                           "math.type",
                                           "math.ult",
                                           "next",
                                           "pairs",
                                           "pcall",
                                           "rawequal",
                                           "rawget",
                                           "rawlen",
                                           "rawset",
                                           "regex.escape",
                                           "regex.find",
                                           "regex.gmatch",
                                           "regex.gsub",
                                           "regex.match",
                                           "select",
                                           "setmetatable",
                                           "string.byte",
                                           "string.char",
                                           "string.format",
                                           "string.len",
                                           "string.lower",
                                           "string.pack",
                                           "string.packsize",
                                           "string.rep",
                                           "string.reverse",
                                           "string.sub",
                                           "string.unpack",
                                           "string.upper",
                                           "table.concat",
                                           "table.insert",
                                           "table.move",
                                           "table.pack",
                                           "table.remove",
                                           "table.sort",
                                           "table.unpack",
                                           "tonumber",
                                           "tostring",
                                           "type",
                                           "utf8.char",
                                           "utf8.charpattern",
                                           "utf8.codepoint",
                                           "utf8.codes",
                                           "utf8.len",
                                           "utf8.offset",
                                           "workflow.activity",
                                           "workflow.complete",
                                           "workflow.hold",
                                           "workflow.input",
                                           "workflow.interact",
                                           "workflow.release",
                                           "xpcall"};
  std::ranges::sort(expected);
  auto expected_json = std::string{"["};
  for (auto const& name : expected) {
    expected_json += std::format(R"({}"{}")", expected_json.size() > 1U ? "," : "", name);
  }
  expected_json += "]";

  // `_G` is not on the list, so the environment is read through `_ENV`.
  auto result = evaluate_v5(R"lua(
local names = {}
for name, value in pairs(_ENV) do
  if type(value) == "table" then
    for member in pairs(value) do names[#names + 1] = name .. "." .. member end
  else
    names[#names + 1] = name
  end
end
table.sort(names)
workflow.complete(json.encode(names)))lua");
  CHECK(completed_with(result) == expected_json);
}

TEST_CASE("lua-5.5-v5 method syntax on strings reaches only the opened string functions", "[lua][v5][surface]") {
  auto result = evaluate_v5(R"lua(
workflow.complete(json.encode({
  ("x").find == nil, ("x").match == nil, ("x").gmatch == nil, ("x").gsub == nil, ("x").dump == nil,
  getmetatable("").__index == string, ("abc"):upper()
})))lua");
  CHECK(completed_with(result) == R"([true,true,true,true,true,true,"ABC"])");
}

TEST_CASE("an older frozen Lua surface does not gain the v5 standard library", "[lua][v5][version]") {
  for (auto const api : {lua::host_api::durable_v3, lua::host_api::durable_v4}) {
    auto result = evaluate_on(api, R"lua(return workflow.complete(json.encode({type(pairs)})))lua");
    CHECK(failed_with(result, "lua_runtime_error"));
  }
}

TEST_CASE("lua-5.5-v5 keeps workflow.input a JSON string", "[lua][v5][json]") {
  auto result = evaluate_v5(R"lua(
local raw = workflow.input()
workflow.complete(json.encode({type(raw), json.decode(raw).n})))lua",
                            {}, R"({"n":3})");
  CHECK(completed_with(result) == R"(["string",3])");
}

TEST_CASE("json.decode maps JSON to Lua values and json.encode writes canonical text", "[lua][v5][json]") {
  auto result = evaluate_v5(R"lua(
local v = json.decode('{"b":[1,2.5,null,{}],"a":"x\\u00e9","c":[],"d":1e2,"e":true,"b":[1,2.5,null,{}]}')
assert(math.type(v.b[1]) == "integer")
assert(math.type(v.b[2]) == "float")
assert(v.b[3] == json.null)
assert(math.type(v.d) == "float")
workflow.complete(json.encode(v)))lua");
  CHECK(completed_with(result) == "{\"a\":\"x\xc3\xa9\",\"b\":[1,2.5,null,{}],\"c\":[],\"d\":100.0,\"e\":true}");
}

TEST_CASE("json.encode writes floats in shortest round-trip form that decodes as a float", "[lua][v5][json]") {
  auto result = evaluate_v5(R"lua(
local encoded = json.encode({1.0, -0.0, 0.1, 1e300, 3, math.maxinteger, "q\"\n"})
local again = json.decode(encoded)
assert(math.type(again[1]) == "float" and math.type(again[5]) == "integer")
workflow.complete(json.encode({encoded})))lua");
  CHECK(completed_with(result) == R"(["[1.0,-0.0,0.1,1e+300,3,9223372036854775807,\"q\\\"\\n\"]"])");
}

TEST_CASE("json.array and json.object choose the encoding of an empty table", "[lua][v5][json]") {
  auto result = evaluate_v5(R"lua(
workflow.complete(json.encode({json.encode(json.array({})), json.encode(json.object({})), json.encode({}),
                               json.encode(json.decode("[]")), json.encode({x = json.array({})})})))lua");
  CHECK(completed_with(result) == R"(["[]","{}","{}","[]","{\"x\":[]}"])");
}

TEST_CASE("json.encode and json.decode refuse what isn't JSON with catchable errors", "[lua][v5][json]") {
  auto result = evaluate_v5(R"lua(
local cycle = {}
cycle.self = cycle
local bad = {
  {1, nil, 3}, {1, a = 2}, {[true] = 1}, 0/0, 1/0, "\255", function() end, cycle, json.array({a = 1}),
  json.object({1}),
}
local refused = 0
for _, value in ipairs(bad) do
  local ok, message = pcall(json.encode, value)
  if not ok and message:sub(1, 12) == "json.encode:" then refused = refused + 1 end
end
local ok_nil = pcall(json.encode, nil)
local decoded = {}
for _, text in ipairs({"{", "[1,]", "18446744073709551615", "\"\\ud800\"x"}) do
  decoded[#decoded + 1] = (pcall(json.decode, text))
end
workflow.complete(json.encode({refused, #bad, ok_nil, decoded, json.decode("9223372036854775807")})))lua");
  CHECK(completed_with(result) == R"([10,10,false,[false,false,false,false],9223372036854775807])");
}

TEST_CASE("lua-5.5-v5 pcall catches script errors", "[lua][v5][pcall]") {
  auto result = evaluate_v5(R"lua(
local ok, message = pcall(error, "boom")
local ok_arg = pcall(string.rep)
local xok, handled = xpcall(function() error({code = 1}) end, function(e) return e.code + 1 end)
local fine, a, b = pcall(function(x) return x, x + 1 end, 1)
workflow.complete(json.encode({ok, message, ok_arg, xok, handled, fine, a, b})))lua");
  CHECK(completed_with(result) == R"([false,"boom",false,false,2,true,1,2])");
}

TEST_CASE("lua-5.5-v5 pcall and xpcall never catch a durable boundary", "[lua][v5][pcall]") {
  for (
      auto const* source : {
          R"lua(local ok = pcall(workflow.activity, "k", "t", "{}")
workflow.complete('{"caught":true}'))lua",
          R"lua(local ok = xpcall(workflow.activity, function(e) workflow.complete('{"handled":true}') return e end, "k", "t", "{}")
workflow.complete('{"caught":true}'))lua",
      }) {
    INFO(source);
    auto result = evaluate_v5(source);
    REQUIRE(result.status_ == workflow::evaluation_status::schedule_activity);
    REQUIRE(result.activity_.has_value());
    CHECK(result.activity_->command_key_ == "k");
    CHECK_FALSE(result.result_json_.has_value());
  }
}

TEST_CASE("lua-5.5-v5 pcall never catches the instruction budget", "[lua][v5][pcall][limit]") {
  // Caught, this loop would run forever: every exhaustion would be swallowed and the loop would go on.
  auto result = evaluate_v5("while true do pcall(function() while true do end end) end",
                            lua::sandbox_limits{.memory_bytes_ = 256U * 1024U, .instructions_ = 20'000});
  CHECK(failed_with(result, "lua_runtime_error"));
}

TEST_CASE("lua-5.5-v5 pcall never catches the memory limit", "[lua][v5][pcall][memory]") {
  auto result = evaluate_v5(R"lua(
local ok = pcall(function() local t = {} for i = 1, 1e7 do t[i] = i end end)
workflow.complete('{"caught":true}'))lua",
                            lua::sandbox_limits{.memory_bytes_ = 256U * 1024U, .instructions_ = 100'000'000});
  CHECK(failed_with(result, "lua_memory_limit"));
}

TEST_CASE("a __close handler cannot change where a v5 evaluation stopped", "[lua][v5][pcall]") {
  auto result = evaluate_v5(R"lua(
do
  local raises <close> = setmetatable({}, {__close = function() error("replaced") end})
  local completes <close> = setmetatable({}, {__close = function() workflow.complete('{"closed":true}') end})
  workflow.activity("k", "t", "{}")
end)lua");
  REQUIRE(result.status_ == workflow::evaluation_status::schedule_activity);
  REQUIRE(result.activity_.has_value());
  CHECK(result.activity_->command_key_ == "k");
}

TEST_CASE("lua-5.5-v5 tostring and string.format never render an address", "[lua][v5][determinism]") {
  auto result = evaluate_v5(R"lua(
local named = setmetatable({}, {__name = "thing"})
local custom = setmetatable({}, {__tostring = function() return "custom" end})
workflow.complete(json.encode({
  tostring({}), tostring(type), tostring(named), string.format("%s|%s|%s", {}, 1, custom), tostring(json.null),
  tostring(custom), tostring(1.5), tostring(nil), (pcall(string.format, "%p", {})), string.format("%5.1f%%", 2.25)
})))lua");
  CHECK(completed_with(result) == R"(["table","function","table","table|1|custom","null","custom","1.5","nil",false,"  2.2%"])");
}

TEST_CASE("lua-5.5-v5 setmetatable refuses collector-timed metamethods and allows the rest", "[lua][v5][determinism]") {
  auto result = evaluate_v5(R"lua(
local Account = {}
Account.__index = Account
function Account.new(n) return setmetatable({n = n}, Account) end
function Account:get() return self.n end
local gc = pcall(setmetatable, {}, {__gc = function() end})
local weak = pcall(setmetatable, {}, {__mode = "k"})
local protected = setmetatable({}, {__metatable = "locked"})
local change = pcall(setmetatable, protected, {})
workflow.complete(json.encode({Account.new(7):get(), gc, weak, change, getmetatable(protected)})))lua");
  CHECK(completed_with(result) == R"([7,false,false,false,"locked"])");
}

TEST_CASE("lua-5.5-v5 library functions charge the budget for the bytes they write", "[lua][v5][metering]") {
  // 64 KiB a call is 4096 instructions: 200 calls are far over a 200,000 budget, though the loop itself is cheap.
  auto const limits = lua::sandbox_limits{.memory_bytes_ = 1024U * 1024U, .instructions_ = 200'000};
  auto       large  = evaluate_v5(R"lua(
for i = 1, 200 do local s = string.rep("x", 65536) end
workflow.complete("{}"))lua",
                                  limits);
  CHECK(failed_with(large, "lua_runtime_error"));
  auto small = evaluate_v5(R"lua(
for i = 1, 200 do local s = string.rep("x", 16) end
workflow.complete("{}"))lua",
                           limits);
  CHECK(completed_with(small) == "{}");
}

TEST_CASE("lua-5.5-v5 json.encode output is bounded by the memory limit", "[lua][v5][memory]") {
  // A table of references to one string is small in Lua and enormous as text.
  auto result = evaluate_v5(R"lua(
local s = string.rep("x", 16384)
local t = {}
for i = 1, 2000 do t[i] = s end
local ok = pcall(json.encode, t)
workflow.complete('{"caught":true}'))lua",
                            lua::sandbox_limits{.memory_bytes_ = 1024U * 1024U, .instructions_ = 100'000'000});
  CHECK(failed_with(result, "lua_memory_limit"));
}

// ---- Sorted iteration (ADR-0011) -----------------------------------------------------------------------------

TEST_CASE("lua-5.5-v5 pairs and next visit numbers, then strings by bytes, then booleans", "[lua][v5][iteration]") {
  auto       result = evaluate_v5(R"lua(
local t = {b = 1, a = 2, [3] = true, [1.5] = 1, [-1] = 0, [true] = 1, [false] = 0, ["10"] = 1, [2] = 1, B = 1}
local by_pairs, by_next = {}, {}
for k in pairs(t) do by_pairs[#by_pairs + 1] = tostring(k) end
local k = next(t)
while k ~= nil do by_next[#by_next + 1] = tostring(k); k = next(t, k) end
workflow.complete(json.encode({by_pairs, by_next})))lua");
  auto const order  = std::string{R"(["-1","1.5","2","3","10","B","a","b","false","true"])"};
  CHECK(completed_with(result) == std::format("[{},{}]", order, order));
}

TEST_CASE("lua-5.5-v5 pairs compares integer and float keys exactly", "[lua][v5][iteration]") {
  auto result = evaluate_v5(R"lua(
local t = {[math.maxinteger] = "max", [1e300] = "big", [math.mininteger] = "min", [-1e300] = "small", [0.5] = "half",
           [0] = "zero", [9007199254740993] = "odd", [9007199254740992.0] = "even"}
local seen = {}
for _, v in pairs(t) do seen[#seen + 1] = v end
workflow.complete(json.encode(seen)))lua");
  CHECK(completed_with(result) == R"(["small","min","zero","half","even","odd","max","big"])");
}

TEST_CASE("lua-5.5-v5 pairs and next refuse reference keys with a catchable error", "[lua][v5][iteration]") {
  auto checked = evaluate_v5(R"lua(
local key = {}
local t = {a = 1, [key] = 2}
local ok_pairs, message = pcall(pairs, t)
local ok_next = pcall(next, {[json.null] = 1})
local ok_after = pcall(next, {a = 1}, type)
workflow.complete(json.encode({ok_pairs, message:sub(-10), ok_next, ok_after, t[key]})))lua");
  CHECK(completed_with(checked) == R"json([false,"(ADR-0011)",false,false,2])json");
}

TEST_CASE("lua-5.5-v5 pairs skips keys cleared during the loop and honours __pairs", "[lua][v5][iteration]") {
  auto result = evaluate_v5(R"lua(
local t = {a = 1, b = 2, c = 3, d = 4}
local seen = {}
for k in pairs(t) do
  seen[#seen + 1] = k
  if k == "a" then t.c = nil end
  t[k] = nil
end
local custom = setmetatable({}, {__pairs = function(self)
  local done = false
  return function() if done then return nil end done = true return "only", 1 end, self, nil
end})
for k, v in pairs(custom) do seen[#seen + 1] = k .. v end
workflow.complete(json.encode({seen, next(t) == nil})))lua");
  CHECK(completed_with(result) == R"([["a","b","d","only1"],true])");
}

TEST_CASE("lua-5.5-v5 next charges the budget for every key it scans", "[lua][v5][iteration][metering]") {
  // 2,000 keys walked with next scan 4,000,000 keys in all: far over the budget, though pairs is cheap.
  auto const limits = lua::sandbox_limits{.memory_bytes_ = 4U * 1024U * 1024U, .instructions_ = 1'000'000};
  auto const fill   = std::string{"local t = {} for i = 1, 2000 do t[i] = i end\n"};
  auto       walked = evaluate_v5(fill + R"lua(local k = next(t) while k do k = next(t, k) end
workflow.complete("{}"))lua",
                                  limits);
  CHECK(failed_with(walked, "lua_runtime_error"));
  auto paired = evaluate_v5(fill + R"lua(for k in pairs(t) do end
workflow.complete("{}"))lua",
                            limits);
  CHECK(completed_with(paired) == "{}");
}

// ---- regex (ADR-0008) ----------------------------------------------------------------------------------------

TEST_CASE("regex.find returns 1-based byte positions and captures, false for one that didn't take part", "[lua][v5][regex]") {
  auto result = evaluate_v5(R"lua(
local a = {regex.find("say: sign-off now", [[\bsign(ing)?[\s-]*off\b]])}
local b = {regex.find("signing off", [[\bsign(ing)?[\s-]*off\b]])}
local c = {regex.find("abc", "x")}
local d = {regex.find("aXbX", "X", 3)}
local e = {regex.find("aXbX", "X", -1)}
local f = {regex.find("abc", "", 10)}
workflow.complete(json.encode({a, b, #c, d, e, #f})))lua");
  CHECK(completed_with(result) == R"json([[6,13,false],[1,11,"ing"],0,[4,4],[4,4],0])json");
}

TEST_CASE("regex.match returns the captures, or the whole match when there are none", "[lua][v5][regex]") {
  auto result = evaluate_v5(R"lua(
local whole = regex.match("turn 42 done", [[\d+]])
local k, v = regex.match("key=value", [[(\w+)=(\w+)]])
local named = regex.match("id: 7", [[(?P<id>\d)]])
local folded = regex.match("HELLO", "(?i)hello")
local letters = regex.match("año 2026", [[\p{L}+]])
workflow.complete(json.encode({whole, k, v, named, folded, letters, regex.match("abc", "z") == nil})))lua");
  CHECK(completed_with(result) == "[\"42\",\"key\",\"value\",\"7\",\"HELLO\",\"a\xc3\xb1o\",true]");
}

TEST_CASE("regex.gmatch iterates non-overlapping matches and skips an empty match where the last one ended", "[lua][v5][regex]") {
  auto result = evaluate_v5(R"lua(
local words, pairs_, empties = {}, {}, {}
for w in regex.gmatch("one two  three", [[\w+]]) do words[#words + 1] = w end
for k, v in regex.gmatch("a=1, b=2", [[(\w)=(\d)]]) do pairs_[#pairs_ + 1] = k .. v end
for e in regex.gmatch("ab", [[x*]]) do empties[#empties + 1] = e end
workflow.complete(json.encode({words, pairs_, #empties})))lua");
  CHECK(completed_with(result) == R"json([["one","two","three"],["a1","b2"],3])json");
}

TEST_CASE("regex.gsub replaces with a template, a table or a function, and counts", "[lua][v5][regex]") {
  auto result = evaluate_v5(R"lua(
local swapped, n1 = regex.gsub("a=1, b=2", [[(\w)=(\d)]], [[\2=\1]])
local mapped, n2 = regex.gsub("cat dog cow", [[\w+]], {cat = "feline", dog = false})
local upper, n3 = regex.gsub("one two", [[\w+]], function(w) return w:upper() end)
local limited, n4 = regex.gsub("aaa", "a", "b", 2)
local spaced = regex.gsub("abc", "", "-")
local slash = regex.gsub("x", "x", [[\\\0]])
local ok = pcall(regex.gsub, "x", "x", [[\q]])
local ok_group = pcall(regex.gsub, "x", "x", [[\1]])
workflow.complete(json.encode({swapped, n1, mapped, n2, upper, n3, limited, n4, spaced, slash, ok, ok_group})))lua");
  CHECK(completed_with(result) == R"json(["1=a, 2=b",2,"feline dog cow",3,"ONE TWO",2,"bba",2,"-a-b-c-","\\x",false,false])json");
}

TEST_CASE("regex.escape quotes metacharacters for a literal search", "[lua][v5][regex]") {
  auto result = evaluate_v5(R"lua(
local literal = "a.b*(c)"
workflow.complete(json.encode({{regex.find("xa.b*(c)", regex.escape(literal))}, regex.find("xaXbbc", regex.escape(literal)) == nil})))lua");
  CHECK(completed_with(result) == R"json([[2,8],true])json");
}

TEST_CASE("regex refuses invalid, oversized and backtracking-only patterns with catchable errors", "[lua][v5][regex]") {
  auto result = evaluate_v5(R"lua(
local function refused(pattern) local ok, message = pcall(regex.find, "x", pattern) return (not ok) and message:sub(1, 6) == "regex:" end
workflow.complete(json.encode({
  refused("("), refused([[(a)\1]]), refused("(?=a)"), refused(string.rep("a", 4097)), refused("\255"),
  refused(string.rep("a", 4096)) == false,
  refused("((((((((((a{1,1000}){1,1000}){1,1000}){1,1000}))))))))"),
})))lua",
                            lua::sandbox_limits{.memory_bytes_ = 4U * 1024U * 1024U, .instructions_ = 10'000'000});
  CHECK(completed_with(result) == R"json([true,true,true,true,true,true,true])json");
}

TEST_CASE("regex charges the budget for the subject it scans and the pattern it compiles", "[lua][v5][regex][metering]") {
  auto const limits  = lua::sandbox_limits{.memory_bytes_ = 4U * 1024U * 1024U, .instructions_ = 200'000};
  auto const subject = std::string{"local s = string.rep(\"a\", 65536)\n"};
  // 100 scans of 64 KiB is 409,600 instructions: over the budget.
  auto scans = evaluate_v5(subject + R"lua(for i = 1, 100 do regex.find(s, "b") end
workflow.complete("{}"))lua",
                           limits);
  CHECK(failed_with(scans, "lua_runtime_error"));
  // 1 KiB patterns cost 16,384 instructions to compile; 40 distinct ones overflow the cache and the budget.
  auto compiles = evaluate_v5(R"lua(for i = 1, 40 do regex.find("x", string.rep("a", 1000) .. i) end
workflow.complete("{}"))lua",
                              limits);
  CHECK(failed_with(compiles, "lua_runtime_error"));
  // The same pattern again is a cache hit: compiled once.
  auto cached = evaluate_v5(R"lua(local p = string.rep("a", 1000) for i = 1, 40 do regex.find("x", p) end
workflow.complete("{}"))lua",
                            limits);
  CHECK(completed_with(cached) == "{}");
}

TEST_CASE("regex matching stays linear on a pattern that makes backtracking engines explode", "[lua][v5][regex]") {
  // (a*)*b against a long run of a's is exponential for a backtracking matcher; RE2 scans it once.
  auto result = evaluate_v5(R"lua(
local s = string.rep("a", 100000)
workflow.complete(json.encode({regex.find(s, "(a*)*b") == nil})))lua");
  CHECK(completed_with(result) == "[true]");
}
