// Verifies the command-neutral cryptographic wrapper contract.
// The suite exercises stable digests, base encodings, secure comparison, random tokens, and UUIDv7 generation while
// keeping Botan and uuidv7-h behind `centurion.engine.crypto`.
#include <catch2/catch_test_macros.hpp>

import centurion.engine.crypto;
import std;

namespace {

namespace crypto = centurion::engine::crypto;

auto hex(std::span<const std::byte> bytes) -> std::string {
  std::string text;
  text.reserve(bytes.size() * 2U);
  for (const auto value : bytes) {
    text += std::format("{:02x}", std::to_integer<unsigned>(value));
  }
  return text;
}

constexpr auto is_lower_hex(char value) -> bool {
  return (value >= '0' && value <= '9') || (value >= 'a' && value <= 'f');
}

auto is_canonical_uuid_v7(std::string_view value) -> bool {
  if (value.size() != 36U || value[8] != '-' || value[13] != '-' || value[14] != '7' || value[18] != '-' ||
      (value[19] != '8' && value[19] != '9' && value[19] != 'a' && value[19] != 'b') || value[23] != '-') {
    return false;
  }
  for (std::size_t index = 0; index < value.size(); ++index) {
    if (index == 8U || index == 13U || index == 18U || index == 23U) {
      continue;
    }
    if (!is_lower_hex(value[index])) {
      return false;
    }
  }
  return true;
}

TEST_CASE("sha256_hex matches FIPS 180-4 known answers", "[crypto]") {
  CHECK(crypto::sha256_hex("") == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
  CHECK(crypto::sha256_hex("abc") == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
  CHECK(crypto::sha256_hex("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq") ==
        "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
  CHECK(crypto::sha256_hex(std::string(1'000'000U, 'a')) == "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
}

TEST_CASE("sha384 matches FIPS 180-4 known answers", "[crypto]") {
  CHECK(hex(crypto::sha384("")) ==
        "38b060a751ac96384cd9327eb1b1e36a21fdb71114be07434c0cc7bf63f6e1da274edebfe76f65fbd51ad2f14898b95b");
  CHECK(hex(crypto::sha384("abc")) ==
        "cb00753f45a35e8bb5a03d699ac65007272c32ab0eded1631a8b605a43ff5bed8086072ba1e7cc2358baeca134c825a7");
}

TEST_CASE("base64_encode matches RFC 4648 test vectors", "[crypto]") {
  CHECK(crypto::base64_encode("") == "");
  CHECK(crypto::base64_encode("f") == "Zg==");
  CHECK(crypto::base64_encode("fo") == "Zm8=");
  CHECK(crypto::base64_encode("foo") == "Zm9v");
  CHECK(crypto::base64_encode("foob") == "Zm9vYg==");
  CHECK(crypto::base64_encode("fooba") == "Zm9vYmE=");
  CHECK(crypto::base64_encode("foobar") == "Zm9vYmFy");
}

TEST_CASE("base64_encode round-trips arbitrary bytes", "[crypto]") {
  const auto bytes = std::string("\x00\xff\x10\x80\x7f", 5U);
  CHECK(crypto::base64_encode(bytes) == "AP8QgH8=");
}

TEST_CASE("base64_decode matches RFC 4648 test vectors", "[crypto]") {
  CHECK(crypto::base64_decode("") == "");
  CHECK(crypto::base64_decode("Zg==") == "f");
  CHECK(crypto::base64_decode("Zm8=") == "fo");
  CHECK(crypto::base64_decode("Zm9v") == "foo");
  CHECK(crypto::base64_decode("Zm9vYmFy") == "foobar");
}

TEST_CASE("base64_decode round-trips arbitrary bytes and ignores whitespace", "[crypto]") {
  const auto bytes = std::string("\x00\xff\x10\x80\x7f", 5U);
  CHECK(crypto::base64_decode(crypto::base64_encode(bytes)) == bytes);
  // A PEM body carries line breaks; they are ignored on decode.
  CHECK(crypto::base64_decode("Zm9v\nYmFy\n") == "foobar");
}

TEST_CASE("base64_decode fails closed on malformed input", "[crypto]") {
  // Non-base64 characters yield no bytes rather than throwing, so a fail-closed
  // caller treats the empty result as a rejection.
  CHECK(crypto::base64_decode("@@@not-base64@@@").empty());
}

TEST_CASE("constant_time_equal compares content and length", "[crypto]") {
  CHECK(crypto::constant_time_equal("", ""));
  CHECK(crypto::constant_time_equal("same-token", "same-token"));
  CHECK_FALSE(crypto::constant_time_equal("same-token", "same-tokeN"));
  CHECK_FALSE(crypto::constant_time_equal("short", "longer-value"));
}

TEST_CASE("random_hex_token yields distinct 256-bit lowercase hex secrets", "[crypto]") {
  const auto first  = crypto::random_hex_token();
  const auto second = crypto::random_hex_token();
  CHECK(first.size() == 64U);
  CHECK(second.size() == 64U);
  CHECK(std::ranges::all_of(first, is_lower_hex));
  CHECK(first != second);
}

TEST_CASE("uuid_v7_source produces canonical identifiers", "[crypto]") {
  crypto::uuid_v7_source source;
  for (int round = 0; round < 100; ++round) {
    CHECK(is_canonical_uuid_v7(source()));
  }
}

TEST_CASE("uuid_v7_source is strictly monotonic and collision-free", "[crypto]") {
  crypto::uuid_v7_source   source;
  std::vector<std::string> identifiers;
  identifiers.reserve(10'000U);
  for (int round = 0; round < 10'000; ++round) {
    identifiers.push_back(source());
  }
  CHECK(std::ranges::is_sorted(identifiers));
  CHECK(std::ranges::adjacent_find(identifiers) == identifiers.end());
}

} // namespace
