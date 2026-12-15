// Contract tests for centurion.engine.json: the parts of the earlier private JSON module the engine
// uses, with the same semantics (number classification and range, RFC 6901
// pointers, member order, classified errors, and the strict writer).
#include <catch2/catch_test_macros.hpp>

import std;
import centurion.engine.json;

namespace json = centurion::engine::json;

namespace {

auto parse(std::string_view text) -> json::document {
  auto document = json::document::parse(text);
  REQUIRE(document.has_value());
  return std::move(*document);
}

auto parse_error(std::string_view text) -> json::error_code {
  auto document = json::document::parse(text);
  REQUIRE_FALSE(document.has_value());
  return document.error().code();
}

} // namespace

TEST_CASE("parsing accepts one JSON value and nothing else", "[json][parse]") {
  CHECK(json::document::parse(R"({"a": [1, 2.5, "x", true, null]})").has_value());
  CHECK(json::document::parse("  42  \n").has_value());
  CHECK(parse_error("") == json::error_code::parse_failed);
  CHECK(parse_error("{") == json::error_code::parse_failed);
  CHECK(parse_error(R"({"a": 1} trailing)") == json::error_code::parse_failed);
  CHECK(parse_error("[1,]") == json::error_code::parse_failed);
  CHECK(parse_error("// comment\n1") == json::error_code::parse_failed);
  CHECK(parse_error("\"\xff\"") == json::error_code::parse_failed);
}

TEST_CASE("a parse failure carries the parser's diagnostic", "[json][parse]") {
  auto document = json::document::parse("{\"a\": }");
  REQUIRE_FALSE(document.has_value());
  CHECK_FALSE(document.error().message().empty());
}

TEST_CASE("nesting deeper than the limit is refused before parsing", "[json][parse]") {
  auto const at_limit = std::string(json::max_depth, '[') + std::string(json::max_depth, ']');
  CHECK(json::document::parse(at_limit).has_value());
  auto const too_deep = std::string(json::max_depth + 1, '[') + std::string(json::max_depth + 1, ']');
  CHECK(parse_error(too_deep) == json::error_code::parse_failed);
  // Brackets inside strings do not count.
  CHECK(json::document::parse("\"" + std::string(json::max_depth + 1, '[') + "\"").has_value());
}

TEST_CASE("integers keep their full 64-bit range and classification", "[json][numbers]") {
  auto const document = parse(R"({"small": 7, "negative": -9223372036854775808,
    "largest_signed": 9223372036854775807, "unsigned": 18446744073709551615, "fraction": 2.5, "exponent": 1e2})");

  auto const small = document.at_key("small").value();
  CHECK(small.type() == json::value_type::signed_integer);
  CHECK(small.get<std::int64_t>().value() == 7);
  CHECK(small.get<std::uint64_t>().value() == 7U);
  CHECK(small.get<double>().value() == 7.0);

  auto const negative = document.at_key("negative").value();
  CHECK(negative.type() == json::value_type::signed_integer);
  CHECK(negative.get<std::int64_t>().value() == std::numeric_limits<std::int64_t>::min());
  CHECK(negative.get<std::uint64_t>().error().code() == json::error_code::wrong_type);

  auto const largest_signed = document.at_key("largest_signed").value();
  CHECK(largest_signed.type() == json::value_type::signed_integer);
  CHECK(largest_signed.get<std::int64_t>().value() == std::numeric_limits<std::int64_t>::max());

  auto const unsigned_value = document.at_key("unsigned").value();
  CHECK(unsigned_value.type() == json::value_type::unsigned_integer);
  CHECK(unsigned_value.get<std::uint64_t>().value() == std::numeric_limits<std::uint64_t>::max());
  CHECK(unsigned_value.get<std::int64_t>().error().code() == json::error_code::wrong_type);

  for (auto const* name : {"fraction", "exponent"}) {
    auto const floating = document.at_key(name).value();
    CHECK(floating.type() == json::value_type::floating);
    CHECK(floating.get<std::int64_t>().error().code() == json::error_code::wrong_type);
  }
  CHECK(document.at_key("fraction")->get<double>().value() == 2.5);
  CHECK(document.at_key("exponent")->get<double>().value() == 100.0);
}

TEST_CASE("a number's spelling decides integer or floating", "[json][numbers]") {
  for (auto const* floating : {"1.0", "1e2", "1E+2", "-1e2", "1.5e1", "10e-1", "0.0", "-0.0", "1e19", "1e+16"}) {
    INFO(floating);
    CHECK(parse(floating).root().type() == json::value_type::floating);
  }
  CHECK(parse("1e2").root().get<double>().value() == 100.0);
  CHECK(parse("-0").root().type() == json::value_type::signed_integer);
  CHECK(parse("[1e2, \"1e2 stays text\"]").at_pointer("/1")->get<std::string_view>().value() == "1e2 stays text");
}

TEST_CASE("integers outside 64 bits are refused, not rounded", "[json][numbers]") {
  CHECK(parse_error("18446744073709551616") == json::error_code::parse_failed);
  CHECK(parse_error("-9223372036854775809") == json::error_code::parse_failed);
  CHECK(parse_error("[100000000000000000000]") == json::error_code::parse_failed);
  CHECK(json::document::parse("100000000000000000000.0").has_value());
}

TEST_CASE("typed reads refuse other types", "[json][types]") {
  auto const document = parse(R"({"s": "text", "b": false, "n": null, "o": {}, "a": []})");
  CHECK(document.at_key("s")->type() == json::value_type::string);
  CHECK(document.at_key("s")->get<std::string_view>().value() == "text");
  CHECK(document.at_key("s")->get<std::string>().value() == "text");
  CHECK(document.at_key("s")->get<bool>().error().code() == json::error_code::wrong_type);
  CHECK(document.at_key("b")->type() == json::value_type::boolean);
  CHECK(document.at_key("b")->get<bool>().value() == false);
  CHECK(document.at_key("b")->get<std::int64_t>().error().code() == json::error_code::wrong_type);
  CHECK(document.at_key("n")->type() == json::value_type::null);
  CHECK(document.at_key("n")->get<std::string_view>().error().code() == json::error_code::wrong_type);
  CHECK(document.at_key("o")->get_array().error().code() == json::error_code::wrong_type);
  CHECK(document.at_key("a")->get_object().error().code() == json::error_code::wrong_type);
}

TEST_CASE("pointers follow RFC 6901", "[json][pointer]") {
  auto const document = parse(R"({"a": {"b": [10, 20, {"c": "deep"}]}, "x/y": 1, "m~n": 2, "": 3})");
  CHECK(document.at_pointer("/a/b/0")->get<std::int64_t>().value() == 10);
  CHECK(document.at_pointer("/a/b/2/c")->get<std::string_view>().value() == "deep");
  CHECK(document.at_pointer("/x~1y")->get<std::int64_t>().value() == 1);
  CHECK(document.at_pointer("/m~0n")->get<std::int64_t>().value() == 2);
  CHECK(document.at_pointer("/")->get<std::int64_t>().value() == 3);
  CHECK(document.at_pointer("")->type() == json::value_type::object);

  for (auto const* missing : {"/nope", "/a/b/3", "/a/b/01", "/a/b/-", "/a/b/x", "/a/b/0/c", "/x~2y", "a"}) {
    INFO(missing);
    CHECK(document.at_pointer(missing).error().code() == json::error_code::not_found);
  }
}

TEST_CASE("pointers work from any value", "[json][pointer]") {
  auto const document = parse(R"({"a": {"b": [10, 20]}})");
  auto const inner    = document.at_pointer("/a").value();
  CHECK(inner.at_pointer("/b/1")->get<std::int64_t>().value() == 20);
}

TEST_CASE("at_key takes the key literally", "[json][key]") {
  auto const document = parse(R"({"a/b": 1, "a": {"b": 2}})");
  CHECK(document.at_key("a/b")->get<std::int64_t>().value() == 1);
  CHECK(document.at_key("missing").error().code() == json::error_code::not_found);
  CHECK(document.at_key("a")->at_key("b")->get<std::int64_t>().value() == 2);
  CHECK(document.at_key("a/b")->at_key("x").error().code() == json::error_code::wrong_type);
}

TEST_CASE("objects iterate in document order", "[json][iterate]") {
  auto const document = parse(R"({"zeta": 1, "alpha": 2, "mid": 3})");
  auto const members  = document.root().get_object().value();
  CHECK(members.size() == 3);
  std::vector<std::string>  keys;
  std::vector<std::int64_t> numbers;
  for (auto const [key, element] : members) {
    keys.emplace_back(key);
    numbers.push_back(element.get<std::int64_t>().value());
  }
  CHECK(keys == std::vector<std::string>{"zeta", "alpha", "mid"});
  CHECK(numbers == std::vector<std::int64_t>{1, 2, 3});
}

TEST_CASE("arrays iterate in order", "[json][iterate]") {
  auto const document = parse(R"(["a", "b", "c"])");
  auto const elements = document.root().get_array().value();
  CHECK(elements.size() == 3);
  std::string joined;
  for (auto const element : elements) {
    joined += element.get<std::string_view>().value();
  }
  CHECK(joined == "abc");
  auto const empty = parse("[]");
  CHECK(empty.root().get_array()->begin() == empty.root().get_array()->end());
}

TEST_CASE("strings decode escapes and keep UTF-8", "[json][strings]") {
  auto const               document = parse(R"(["line\nbreak", "quote\"", "é", "é", "😀"])");
  auto const               elements = document.root().get_array().value();
  std::vector<std::string> decoded;
  for (auto const element : elements) {
    decoded.emplace_back(element.get<std::string_view>().value());
  }
  CHECK(decoded == std::vector<std::string>{"line\nbreak", "quote\"", "é", "é", "😀"});
}

TEST_CASE("a duplicate key keeps its last value", "[json][keys]") {
  // RFC 8259 leaves duplicates undefined. As in JavaScript and Python, the
  // last occurrence wins and the object holds the key once. (the earlier private JSON module kept
  // every occurrence and returned the first.)
  auto const document = parse(R"({"a": 1, "b": 2, "a": 3})");
  CHECK(document.root().get_object()->size() == 2);
  CHECK(document.at_key("a")->get<std::int64_t>().value() == 3);
  CHECK(document.at_pointer("/a")->get<std::int64_t>().value() == 3);
}

TEST_CASE("values stay valid when the document moves", "[json][lifetime]") {
  auto       first  = parse(R"({"k": "kept"})");
  auto const handle = first.at_key("k").value();
  auto const moved  = std::move(first);
  CHECK(handle.get<std::string_view>().value() == "kept");
  CHECK(moved.at_key("k")->get<std::string_view>().value() == "kept");
}

TEST_CASE("the writer builds compact JSON with automatic separators", "[json][writer]") {
  json::writer writer;
  writer.begin_object()
      .key("name")
      .value("demo")
      .key("items")
      .begin_array()
      .value(1)
      .value("two")
      .null()
      .value(true)
      .end_array()
      .key("empty")
      .begin_object()
      .end_object()
      .end_object();
  CHECK(writer.finish().value() == R"({"name":"demo","items":[1,"two",null,true],"empty":{}})");
}

TEST_CASE("the writer escapes strings per RFC 8259", "[json][writer]") {
  json::writer writer;
  writer.value(std::string_view{"q\" b\\ n\n t\t c\x01 é"});
  CHECK(writer.finish().value() == "\"q\\\" b\\\\ n\\n t\\t c\\u0001 é\"");
}

TEST_CASE("the writer writes integers of every width by signedness", "[json][writer]") {
  json::writer writer;
  writer.begin_array()
      .value(std::int16_t{-3})
      .value(std::uint32_t{4000000000U})
      .value(std::size_t{5})
      .value(std::numeric_limits<std::int64_t>::min())
      .value(std::numeric_limits<std::uint64_t>::max())
      .value(false)
      .end_array();
  CHECK(writer.finish().value() == "[-3,4000000000,5,-9223372036854775808,18446744073709551615,false]");
}

TEST_CASE("the writer writes doubles in shortest round-trip form", "[json][writer]") {
  json::writer writer;
  writer.begin_array().value(0.1).value(2.5).value(100.0).value(1e300).value(-0.0).end_array();
  auto const text = writer.finish().value();
  CHECK(text == "[0.1,2.5,100,1e+300,-0]");
  auto const reread = parse(text);
  CHECK(reread.at_pointer("/0")->get<double>().value() == 0.1);
  CHECK(reread.at_pointer("/3")->get<double>().value() == 1e300);
}

TEST_CASE("the writer refuses non-finite doubles", "[json][writer]") {
  for (double const bad : {std::numeric_limits<double>::quiet_NaN(), std::numeric_limits<double>::infinity()}) {
    json::writer writer;
    writer.begin_array().value(bad).end_array();
    CHECK(writer.finish().error().code() == json::error_code::non_finite_number);
  }
}

TEST_CASE("writer misuse is a sticky malformed_document error", "[json][writer]") {
  auto const failure = [](auto&& build) {
    json::writer writer;
    build(writer);
    auto result = writer.finish();
    REQUIRE_FALSE(result.has_value());
    return result.error().code();
  };
  CHECK(failure([](json::writer& w) { w.begin_object().value(1).end_object(); }) == json::error_code::malformed_document);
  CHECK(failure([](json::writer& w) { w.key("k"); }) == json::error_code::malformed_document);
  CHECK(failure([](json::writer& w) { w.begin_array().end_object(); }) == json::error_code::malformed_document);
  CHECK(failure([](json::writer& w) { w.begin_object().key("a").key("b"); }) == json::error_code::malformed_document);
  CHECK(failure([](json::writer& w) { w.begin_object().key("a").end_object(); }) == json::error_code::malformed_document);
  CHECK(failure([](json::writer& w) { w.begin_array(); }) == json::error_code::malformed_document);
  CHECK(failure([](json::writer& w) { w.value(1).value(2); }) == json::error_code::malformed_document);
  CHECK(failure([](json::writer& w) { static_cast<void>(w); }) == json::error_code::malformed_document);
  CHECK(failure([](json::writer& w) { w.value(static_cast<char const*>(nullptr)); }) == json::error_code::malformed_document);
  // The first error wins and later calls change nothing.
  json::writer writer;
  writer.key("early").value(std::numeric_limits<double>::infinity());
  CHECK(writer.finish().error().code() == json::error_code::malformed_document);
}

TEST_CASE("finish is one-shot", "[json][writer]") {
  json::writer writer;
  writer.value(1);
  CHECK(writer.finish().value() == "1");
  CHECK(writer.finish().error().code() == json::error_code::malformed_document);
}

TEST_CASE("parsed values re-emit, members in order", "[json][writer]") {
  auto const   document = parse(R"({"z": [1, -2, 18446744073709551615, 2.5, "s", true, null], "a": {"k": {}}})");
  json::writer writer;
  writer.begin_object().key("embedded").value(document.root()).end_object();
  CHECK(writer.finish().value() == R"({"embedded":{"z":[1,-2,18446744073709551615,2.5,"s",true,null],"a":{"k":{}}}})");
}

TEST_CASE("minify renders a parsed value compactly, members in order", "[json][writer]") {
  auto const document = parse("{ \"z\" : [ 1 , 2.5 , \"s\" ] ,\n  \"a\" : { } }");
  CHECK(json::minify(document.root()).value() == R"({"z":[1,2.5,"s"],"a":{}})");
  CHECK(json::minify(document.at_key("z").value()).value() == "[1,2.5,\"s\"]");
}
