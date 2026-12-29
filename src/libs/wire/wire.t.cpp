// The daemon protocol's framing and envelope: golden frames pin the encoding, and malformed input is refused.
#include <catch2/catch_test_macros.hpp>

import std;
import centurion.engine.wire;

namespace {

namespace wire = centurion::engine::wire;

// Reads a golden frame body, without its trailing newline.
auto golden(std::string_view name) -> std::string {
  auto file = std::ifstream(std::filesystem::path(CENTURION_ENGINE_WIRE_GOLDEN) / name, std::ios::binary);
  REQUIRE(file.good());
  auto text = std::string(std::istreambuf_iterator<char>(file), {});
  while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) {
    text.pop_back();
  }
  return text;
}

auto encoded(wire::client_message const& message) -> std::string {
  auto text = wire::encode(message);
  REQUIRE(text.has_value());
  return *text;
}

auto encoded(wire::server_message const& message) -> std::string {
  auto text = wire::encode(message);
  REQUIRE(text.has_value());
  return *text;
}

constexpr auto run_id = std::string_view{"01a248f8-b455-7ae6-9b02-f01a5a8a1e7d"};

} // namespace

TEST_CASE("client messages encode to the golden frames", "[wire]") {
  CHECK(encoded(wire::hello{.protocols_ = {1}, .client_ = "libraryapp/3.2", .scope_ = "app"}) == golden("hello.json"));
  CHECK(encoded(wire::request{
            .id_ = 7, .op_ = "run.follow", .args_json_ = std::format(R"({{ "run_id": "{}", "after_sequence": 3 }})", run_id)}) ==
        golden("request.json"));
  CHECK(encoded(wire::cancel{.id_ = 7}) == golden("cancel.json"));
}

TEST_CASE("server messages encode to the golden frames", "[wire]") {
  CHECK(encoded(wire::welcome{.protocol_  = 1,
                              .engine_    = "0.1.0",
                              .principal_ = "unix:501:app",
                              .ops_       = {"run.get", "run.list", "run.follow", "activity.pending"},
                              .limits_    = {},
                              .server_    = "libraryapp 3.2.0",
                              .contracts_ = "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"}) ==
        golden("welcome.json"));
  CHECK(encoded(wire::response{.id_ = 7, .outcome_ = R"({"runs":[],"next":null})"}) == golden("response-result.json"));
  CHECK(encoded(wire::response{.id_      = 8,
                               .outcome_ = std::unexpected(wire::failure{.code_         = wire::status::not_found,
                                                                         .message_      = "workflow run does not exist",
                                                                         .details_json_ = "{}"})}) ==
        golden("response-error.json"));
  CHECK(encoded(wire::event{.id_ = 7, .data_json_ = R"({"sequence":4,"type":"activity_completed"})"}) == golden("event.json"));
  CHECK(encoded(wire::stream_end{.id_ = 7, .reason_ = wire::end_reason::terminal, .cursor_ = 9}) == golden("end.json"));
  CHECK(encoded(wire::connection_error{.failure_   = {.code_         = wire::status::unsupported_protocol,
                                                      .message_      = "no common protocol version",
                                                      .details_json_ = "{}"},
                                       .supported_ = {1}}) == golden("error-unsupported-protocol.json"));
}

TEST_CASE("every golden frame decodes and encodes back to itself", "[wire]") {
  for (auto const* name : {"hello.json", "request.json", "cancel.json"}) {
    INFO(name);
    auto message = wire::parse_client_message(golden(name));
    REQUIRE(message.has_value());
    CHECK(encoded(*message) == golden(name));
  }
  for (auto const* name : {"welcome.json", "response-result.json", "response-error.json", "event.json", "end.json",
                           "error-unsupported-protocol.json"}) {
    INFO(name);
    auto message = wire::parse_server_message(golden(name));
    REQUIRE(message.has_value());
    CHECK(encoded(*message) == golden(name));
  }
}

TEST_CASE("decoded messages carry their fields", "[wire]") {
  auto request = wire::parse_client_message(golden("request.json"));
  REQUIRE(request.has_value());
  auto const& value = std::get<wire::request>(*request);
  CHECK(value.id_ == 7);
  CHECK(value.op_ == "run.follow");
  CHECK(value.args_json_ == std::format(R"({{"run_id":"{}","after_sequence":3}})", run_id));

  auto failed = wire::parse_server_message(golden("response-error.json"));
  REQUIRE(failed.has_value());
  auto const& response = std::get<wire::response>(*failed);
  REQUIRE_FALSE(response.outcome_.has_value());
  CHECK(response.outcome_.error().code_ == wire::status::not_found);
}

TEST_CASE("a welcome names its server and contracts, and one from an older daemon decodes without them", "[wire]") {
  auto current = wire::parse_server_message(golden("welcome.json"));
  REQUIRE(current.has_value());
  CHECK(std::get<wire::welcome>(*current).server_ == "libraryapp 3.2.0");
  CHECK(std::get<wire::welcome>(*current).contracts_ == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
  auto older = wire::parse_server_message(R"({"type":"welcome","protocol":1,"engine":"0.1.0","principal":"app","ops":[]})");
  REQUIRE(older.has_value());
  CHECK(std::get<wire::welcome>(*older).server_.empty());
  CHECK(std::get<wire::welcome>(*older).contracts_.empty());
  CHECK(std::get<wire::welcome>(*older).schema_ == 0);
  auto const with_schema =
      encoded(wire::welcome{.protocol_ = 1, .engine_ = "0.1.0", .principal_ = "app", .ops_ = {}, .limits_ = {}, .schema_ = 15});
  CHECK(with_schema.find(R"("schema":15)") != std::string::npos);
  auto read_back = wire::parse_server_message(with_schema);
  REQUIRE(read_back.has_value());
  CHECK(std::get<wire::welcome>(*read_back).schema_ == 15);
  CHECK(
      encoded(*older) ==
      R"({"type":"welcome","protocol":1,"engine":"0.1.0","principal":"app","ops":[],"limits":{"max_frame_bytes":8388608,"max_in_flight":64}})");
  auto wrong = wire::parse_server_message(R"({"type":"welcome","protocol":1,"principal":"app","ops":[],"server":7})");
  CHECK_FALSE(wrong.has_value());
}

TEST_CASE("a hello without a scope gets the default one, and an invalid scope is refused", "[wire]") {
  auto plain = wire::parse_client_message(R"({"type":"hello","protocols":[1]})");
  REQUIRE(plain.has_value());
  CHECK(std::get<wire::hello>(*plain).scope_ == "default");
  for (auto const* scope : {"", "App", "has space", "0123456789012345678901234567890123456789012345678901234567890123x"}) {
    INFO(scope);
    auto refused = wire::parse_client_message(std::format(R"({{"type":"hello","protocols":[1],"scope":"{}"}})", scope));
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().code() == wire::error_code::malformed);
  }
}

TEST_CASE("unknown fields are ignored, but a request's args must be an object", "[wire]") {
  CHECK(wire::parse_client_message(R"({"type":"cancel","id":1,"later":true})").has_value());
  auto refused = wire::parse_client_message(R"({"type":"request","id":1,"op":"run.get","args":[1]})");
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error().code() == wire::error_code::malformed);
  auto encode = wire::encode(wire::client_message{wire::request{.id_ = 1, .op_ = "run.get", .args_json_ = "[1]"}});
  CHECK_FALSE(encode.has_value());
}

TEST_CASE("a frame that is malformed or of the other side's type is refused", "[wire]") {
  auto const check = [](std::string_view body, wire::error_code expected) {
    INFO(body);
    auto parsed = wire::parse_client_message(body);
    REQUIRE_FALSE(parsed.has_value());
    CHECK(parsed.error().code() == expected);
  };
  check("not json", wire::error_code::malformed);
  check("[1]", wire::error_code::malformed);
  check(R"({"id":1})", wire::error_code::malformed);
  check(R"({"type":"request","op":"run.get"})", wire::error_code::malformed);
  check(R"({"type":"request","id":-1,"op":"run.get"})", wire::error_code::malformed);
  check(R"({"type":"welcome","protocol":1,"principal":"x","ops":[]})", wire::error_code::unexpected);
  check(R"({"type":"subscribe","id":1})", wire::error_code::unexpected);
}

TEST_CASE("the reader splits a stream fed in any pieces into frames", "[wire]") {
  auto stream = std::string{};
  for (auto const* body : {R"({"type":"cancel","id":1})", R"({})", R"({"type":"cancel","id":2})"}) {
    auto frame = wire::encode_frame(body);
    REQUIRE(frame.has_value());
    stream += *frame;
  }
  CHECK(stream.substr(0, 4) == std::string("\0\0\0\x18", 4));

  auto reader = wire::frame_reader{};
  auto bodies = std::vector<std::string>{};
  for (auto const byte : stream) {
    reader.feed(std::string_view{&byte, 1});
    auto next = reader.next();
    REQUIRE(next.has_value());
    if (*next) {
      bodies.push_back(std::move(**next));
    }
  }
  CHECK(bodies == std::vector<std::string>{R"({"type":"cancel","id":1})", R"({})", R"({"type":"cancel","id":2})"});
  CHECK(reader.buffered() == 0);
}

TEST_CASE("an oversized frame fails the reader for good", "[wire]") {
  auto reader = wire::frame_reader{16};
  auto frame  = wire::encode_frame(std::string(17, ' '));
  REQUIRE(frame.has_value());
  reader.feed(frame->substr(0, 4));
  auto first = reader.next();
  REQUIRE_FALSE(first.has_value());
  CHECK(first.error().code() == wire::error_code::oversized);
  reader.feed(*wire::encode_frame("{}"));
  CHECK_FALSE(reader.next().has_value());
}

TEST_CASE("negotiation picks the highest version both speak", "[wire]") {
  auto const supported = std::array<std::uint32_t, 2>{1, 2};
  CHECK(wire::negotiate(wire::hello{.protocols_ = {1, 2, 3}, .client_ = "test", .scope_ = "default"}, supported) == 2U);
  CHECK(wire::negotiate(wire::hello{.protocols_ = {1}, .client_ = "test", .scope_ = "default"}, supported) == 1U);
  CHECK_FALSE(wire::negotiate(wire::hello{.protocols_ = {3}, .client_ = "test", .scope_ = "default"}, supported).has_value());
}

TEST_CASE("status names round-trip, and an unknown one reads as none", "[wire]") {
  for (auto const code : {wire::status::invalid, wire::status::not_found, wire::status::conflict, wire::status::fenced,
                          wire::status::resource_exhausted, wire::status::unavailable, wire::status::unsupported,
                          wire::status::protocol, wire::status::internal, wire::status::unsupported_protocol}) {
    CHECK(wire::parse_status(wire::to_string(code)) == code);
  }
  CHECK_FALSE(wire::parse_status("teapot").has_value());
}
