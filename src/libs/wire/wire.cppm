/// @file
/// @brief The daemon protocol's framing, handshake and message envelope, with no sockets and no
/// workflow concepts.
///
/// A frame is a 4-byte unsigned big-endian length, then that many bytes of one UTF-8 JSON object. The first
/// client frame is `hello`; the server answers `welcome` or a connection `error`. After that a client sends
/// `request` and `cancel`, and the server sends `response`, `event`, `end` and `error`. What each operation's
/// `args`, `result` and `data` hold is the transport's business; here they are JSON text, checked to be JSON.
/// The contract is docs/protocol.md, and the golden frames under this module's `testdata/` pin it.
export module centurion.engine.wire;

import std;
import centurion.engine.error;
import centurion.engine.json;

namespace centurion::engine::wire {

/// Stable classification of wire failures. Each one ends the connection with a `protocol` error.
export enum class error_code {
  oversized, ///< A frame's announced length exceeds the limit.
  malformed, ///< A frame isn't one JSON object, or a message's fields are missing or of the wrong type.
  unexpected ///< A well-formed message of a type this side doesn't accept here.
};

/// The wire's classified error.
export using error = centurion::engine::error::basic_error<error_code>;

/// The protocol version this module speaks.
export inline constexpr std::uint32_t protocol_version = 1;
/// Bytes in a frame's length prefix.
export inline constexpr std::size_t header_bytes = 4;
/// A frame's default size limit, excluding the prefix: 8 MiB.
export inline constexpr std::size_t default_max_frame_bytes = std::size_t{8} * 1024 * 1024;
/// The largest limit a daemon may be configured with: 64 MiB.
export inline constexpr std::size_t max_frame_bytes_ceiling = std::size_t{64} * 1024 * 1024;

/// Prefixes @p body with its length.
/// @param body One JSON object's text.
/// @return The frame, or `oversized` when @p body exceeds `max_frame_bytes_ceiling`.
export [[nodiscard]] auto encode_frame(std::string_view body) -> std::expected<std::string, error>;

/// Splits a byte stream into frame bodies. Feed it what the socket reads, in any pieces, then take whole
/// frames. Failures are sticky: once a frame is oversized the stream can't be resynchronized.
export class frame_reader {
  std::string                _buffer;
  std::size_t                _offset{};
  std::size_t                _max_frame_bytes;
  std::optional<std::string> _failure;

public:
  /// Creates a reader.
  /// @param max_frame_bytes The largest body accepted.
  explicit frame_reader(std::size_t max_frame_bytes = default_max_frame_bytes);

  /// Appends bytes read from the stream.
  /// @param bytes The bytes.
  auto feed(std::string_view bytes) -> void;

  /// Takes the next whole frame's body.
  /// @return The body; none when no whole frame is buffered yet; or `oversized`, again on every later call.
  [[nodiscard]] auto next() -> std::expected<std::optional<std::string>, error>;

  /// Returns the bytes buffered and not yet taken.
  /// @return The count.
  [[nodiscard]] auto buffered() const noexcept -> std::size_t;
};

/// The error codes a response or a connection error carries.
export enum class status {
  invalid,              ///< The request is malformed: unknown op, unknown or missing args, a bad value.
  not_found,            ///< The thing named doesn't exist, or the principal may not see it.
  conflict,             ///< A request key was reused for another request, or state changed underneath it.
  fenced,               ///< A worker's lease is no longer current.
  resource_exhausted,   ///< A limit was reached: too many requests in flight, a full queue.
  unavailable,          ///< The daemon can't serve now: it is stopping, or retiring.
  unsupported,          ///< The operation exists in the protocol but not in this daemon.
  protocol,             ///< The connection broke the protocol; it is closed after this error.
  internal,             ///< The daemon failed.
  unsupported_protocol, ///< No protocol version in `hello` is one the server speaks.
};

/// Returns the wire spelling of @p code, such as `not_found`.
/// @param code The code.
/// @return Its name.
export [[nodiscard]] auto to_string(status code) noexcept -> std::string_view;

/// Reads a wire spelling.
/// @param name The name.
/// @return The code, or none for a name this version doesn't know.
export [[nodiscard]] auto parse_status(std::string_view name) noexcept -> std::optional<status>;

/// An error's code, message and details.
export struct failure {
  status      code_{status::internal}; ///< The classification.
  std::string message_;                ///< One line for a person.
  std::string details_json_{"{}"};     ///< A JSON object with structured details.
};

/// Returns whether @p scope is a valid principal scope: 1 to 64 of `a-z`, `0-9`, `.`, `_` and `-`.
/// @param scope The scope.
/// @return Whether it is valid.
export [[nodiscard]] auto valid_scope(std::string_view scope) noexcept -> bool;

/// The client's first frame.
export struct hello {
  std::vector<std::uint32_t> protocols_{protocol_version}; ///< Versions the client speaks.
  std::string                client_;                      ///< The client's name and version, for logs.
  std::string                scope_{"default"};            ///< The principal's scope (`valid_scope`).
};

/// The limits a server announces.
export struct connection_limits {
  std::uint64_t max_frame_bytes_{default_max_frame_bytes}; ///< The largest frame body either side may send.
  std::uint64_t max_in_flight_{64};                        ///< Requests a connection may have open at once.
};

/// The server's answer to `hello`.
export struct welcome {
  std::uint32_t            protocol_{protocol_version}; ///< The version chosen.
  std::string              engine_;                     ///< The engine's version.
  std::string              principal_;                  ///< Who the server says the client is.
  std::vector<std::string> ops_;                        ///< The operations this server serves.
  connection_limits        limits_{};                   ///< The connection's limits.
  /// The daemon binary's name and version, such as `centurion 0.2.0`; empty from a daemon that sends none.
  std::string server_{};
  /// A digest of the activity contracts the daemon serves, 64 lowercase hexadecimal digits; empty from a
  /// daemon that sends none.
  std::string contracts_{};
  /// The newest engine schema migration the daemon's program knows; 0 from a daemon that sends none.
  std::uint64_t schema_{};
};

/// One operation.
export struct request {
  std::uint64_t id_{};            ///< Client-chosen; unique among the connection's open requests.
  std::string   op_;              ///< The operation, such as `run.get`.
  std::string   args_json_{"{}"}; ///< A JSON object.
};

/// The answer to a unary request: a result or an error.
export struct response {
  std::uint64_t                       id_{};      ///< The request's id.
  std::expected<std::string, failure> outcome_{}; ///< The result's JSON, or the error.
};

/// One item of a stream.
export struct event {
  std::uint64_t id_{};      ///< The request that opened the stream.
  std::string   data_json_; ///< The item's JSON.
};

/// Why a stream ended.
export enum class end_reason {
  terminal,  ///< The thing followed finished.
  cancelled, ///< The client cancelled it.
  lagging,   ///< The client didn't keep up; resume from the cursor.
  shutdown,  ///< The server is stopping; resume from the cursor elsewhere or later.
};

/// Returns the wire spelling of @p reason.
/// @param reason The reason.
/// @return Its name.
export [[nodiscard]] auto to_string(end_reason reason) noexcept -> std::string_view;

/// The end of a stream.
export struct stream_end {
  std::uint64_t id_{};                         ///< The request that opened the stream.
  end_reason    reason_{end_reason::terminal}; ///< Why.
  std::uint64_t cursor_{};                     ///< Where to resume from, such as the last sequence sent.
};

/// Stops the stream or long poll a request opened.
export struct cancel {
  std::uint64_t id_{}; ///< The request.
};

/// An error about the connection rather than one request; the server closes after sending it.
export struct connection_error {
  failure                    failure_{};   ///< The error.
  std::vector<std::uint32_t> supported_{}; ///< For `unsupported_protocol`, the versions the server speaks.
};

/// A message a client sends.
export using client_message = std::variant<hello, request, cancel>;
/// A message a server sends.
export using server_message = std::variant<welcome, response, event, stream_end, connection_error>;

/// Encodes a message as one JSON object, fields in the order docs/protocol.md gives. Embedded JSON (args,
/// results, data, details) is checked and written minified.
/// @param message The message.
/// @return The JSON text (not yet framed), or `malformed` when embedded JSON isn't valid.
export [[nodiscard]] auto encode(client_message const& message) -> std::expected<std::string, error>;

/// Encodes a server message; see the client overload.
/// @param message The message.
/// @return The JSON text, or `malformed`.
export [[nodiscard]] auto encode(server_message const& message) -> std::expected<std::string, error>;

/// Decodes a frame a client sent. Fields the message type doesn't define are ignored, so a later protocol 1
/// client may add some; a request's `args` are kept whole for the operation to check.
/// @param body The frame's body.
/// @return The message; `malformed` for bad JSON, a missing or mistyped field, or an invalid scope;
///         `unexpected` for a type only servers send or one this version doesn't know.
export [[nodiscard]] auto parse_client_message(std::string_view body) -> std::expected<client_message, error>;

/// Decodes a frame a server sent; unknown fields are ignored.
/// @param body The frame's body.
/// @return The message, `malformed` or `unexpected`.
export [[nodiscard]] auto parse_server_message(std::string_view body) -> std::expected<server_message, error>;

/// Chooses the protocol version for a connection: the highest one both sides speak.
/// @param offered The client's `hello`.
/// @param supported The versions the server speaks.
/// @return The version, or none.
export [[nodiscard]] auto negotiate(hello const& offered, std::span<std::uint32_t const> supported)
    -> std::optional<std::uint32_t>;

} // namespace centurion::engine::wire
