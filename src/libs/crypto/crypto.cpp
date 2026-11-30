/**
 * @file
 * @brief Implements the engine's vendored cryptographic and UUID operations.
 *
 * The implementation confines Botan and uuidv7-h behind the `centurion.engine.crypto` boundary and provides stable digest,
 * encoding, identity, and constant-time comparison behavior to higher layers.
 * @see centurion.engine.crypto
 */
module;

#include <botan_all.h>
#include <uuidv7.h>

module centurion.engine.crypto;

import std;

namespace centurion::engine::crypto {
namespace {

auto as_bytes(std::string_view text) -> std::span<const std::uint8_t> {
  return {reinterpret_cast<const std::uint8_t*>(text.data()), text.size()};
}

} // namespace

auto sha256_hex(std::string_view input) -> std::string {
  const auto hash   = Botan::HashFunction::create_or_throw("SHA-256");
  const auto digest = hash->process(as_bytes(input));
  return Botan::hex_encode(digest, false);
}

auto sha384(std::string_view input) -> std::array<std::byte, 48> {
  const auto                hash   = Botan::HashFunction::create_or_throw("SHA-384");
  const auto                digest = hash->process(as_bytes(input));
  std::array<std::byte, 48> result{};
  std::ranges::transform(digest, result.begin(), [](std::uint8_t value) { return static_cast<std::byte>(value); });
  return result;
}

auto base64_encode(std::string_view bytes) -> std::string {
  return Botan::base64_encode(as_bytes(bytes).data(), bytes.size());
}

auto base64_decode(std::string_view text) -> std::string {
  try {
    const auto decoded = Botan::base64_decode(text, /*ignore_ws=*/true);
    return std::string(reinterpret_cast<const char*>(decoded.data()), decoded.size());
  } catch (const std::exception&) {
    // Botan throws Botan::Invalid_Argument on malformed input; a fail-closed
    // caller treats an empty result as "no decodable bytes".
    return {};
  }
}

auto constant_time_equal(std::string_view left, std::string_view right) noexcept -> bool {
  if (left.size() != right.size()) {
    return false;
  }
  return Botan::constant_time_compare(as_bytes(left), as_bytes(right));
}

auto random_hex_token() -> std::string {
  std::array<std::uint8_t, 32> secret{};
  Botan::system_rng().randomize(secret);
  return Botan::hex_encode(secret, false);
}

auto uuid_v7_source::operator()() -> std::string {
  const auto milliseconds = static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count());

  std::scoped_lock             lock(_mutex);
  std::array<std::uint8_t, 10> entropy{};
  Botan::system_rng().randomize(entropy);

  std::array<std::uint8_t, 16> identifier{};
  auto status = uuidv7_generate(identifier.data(), milliseconds, entropy.data(), _has_previous ? _previous.data() : nullptr);
  if (status < 0) {
    // Unrepresentable timestamp or exhausted same-millisecond counter: restart
    // the monotonic chain rather than fail — a fresh random identifier is
    // still unique, it merely abandons ordering relative to the previous one.
    status = uuidv7_generate(identifier.data(), milliseconds, entropy.data(), nullptr);
  }
  _previous     = identifier;
  _has_previous = status >= 0;

  std::array<char, 37> text{};
  uuidv7_to_string(identifier.data(), text.data());
  return std::string(text.data(), 36U);
}

} // namespace centurion::engine::crypto
