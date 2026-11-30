/**
 * @file
 * @brief Defines the command-neutral cryptography and identity-generation API.
 *
 * The engine and its consumers use this module for hashes, encodings, secure comparisons, random tokens, and UUIDv7
 * identities without depending directly on vendored libraries.
 */
export module centurion.engine.crypto;

import std;

namespace centurion::engine::crypto {

/**
 * @brief Compute the SHA-256 digest of @p input.
 * @param input Bytes to hash.
 * @return 64 lowercase hex characters.
 */
export auto sha256_hex(std::string_view input) -> std::string;

/**
 * @brief Compute the SHA-384 digest of @p input.
 * @param input Bytes to hash.
 * @return The 48-byte raw digest.
 */
export auto sha384(std::string_view input) -> std::array<std::byte, 48>;

/**
 * @brief Encode @p bytes as standard RFC 4648 base64 with `=` padding.
 * @param bytes Raw bytes to encode.
 * @return Base64 text.
 */
export auto base64_encode(std::string_view bytes) -> std::string;

/**
 * @brief Decode standard RFC 4648 base64 @p text, ignoring embedded whitespace.
 *
 * Whitespace (including the line breaks a PEM body carries) is skipped, so the
 * body of a `-----BEGIN …-----`-delimited block decodes directly. Malformed
 * (non-base64) input yields an empty result rather than throwing, so callers on
 * a fail-closed path can treat "no bytes" as a rejection.
 *
 * @param text Base64 text, optionally containing whitespace.
 * @return The decoded raw bytes, or an empty string when @p text is not valid base64.
 */
export auto base64_decode(std::string_view text) -> std::string;

/**
 * @brief Compare two byte sequences without a data-dependent early exit.
 *
 * Only the *lengths* may influence timing; differing lengths return false
 * immediately, so use it where lengths are public (fixed-size tokens/digests).
 *
 * @param left First operand.
 * @param right Second operand.
 * @return True when both sequences are byte-identical.
 */
export auto constant_time_equal(std::string_view left, std::string_view right) noexcept -> bool;

/**
 * @brief Generate a fresh 256-bit secret from the operating-system CSPRNG.
 * @return 64 lowercase hex characters.
 */
export auto random_hex_token() -> std::string;

/**
 * @brief Thread-safe generator of canonical RFC 9562 UUIDv7 identifiers.
 *
 * Random bits come from the operating-system CSPRNG; identifiers produced by
 * one source are strictly monotonically increasing, including within a single
 * millisecond (per-source counter).
 */
export class uuid_v7_source {
  std::mutex                   _mutex;
  std::array<std::uint8_t, 16> _previous{};
  bool                         _has_previous{false};

public:
  /**
   * @brief Generate one fresh UUIDv7 identifier.
   * @return Lowercase hyphenated UUID text.
   */
  auto operator()() -> std::string;
};

} // namespace centurion::engine::crypto
