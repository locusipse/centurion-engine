/// @file
/// @brief The engine daemon's C++ client (ADR-0014): connect to a daemon's socket, handshake, call operations and
/// follow runs, over the protocol in docs/protocol.md.
///
/// A `connection` is blocking and sends one request at a time, which is all a command-line caller needs. Results are
/// the operations' JSON, as protocol.md describes them; a refused operation is an error whose code is the protocol's.
export module centurion.engine.client;

import std;
import centurion.engine.error;
import centurion.engine.wire;

namespace centurion::engine::client {

/// Stable classification of client failures: how the connection failed, or the code the daemon refused with.
export enum class error_code {
  connect,            ///< No daemon listens on the socket, or it can't be reached.
  closed,             ///< The daemon closed the connection.
  timeout,            ///< Nothing came back in time.
  protocol,           ///< A frame broke the protocol, from either side.
  invalid,            ///< The daemon refused the request as malformed.
  not_found,          ///< The thing named doesn't exist, or this principal may not see it.
  conflict,           ///< A request key was reused for another request, or state changed underneath it.
  fenced,             ///< A worker's lease is no longer current.
  resource_exhausted, ///< A limit was reached.
  unavailable,        ///< The daemon can't serve now, such as while it stops.
  unsupported,        ///< The daemon doesn't serve the operation, or no protocol version is shared.
  internal,           ///< The daemon failed.
};

/// The client's classified error.
export using error = centurion::engine::error::basic_error<error_code>;

/// Maps a protocol error code to the client's.
/// @param status The protocol's code.
/// @return The client's code.
export [[nodiscard]] auto to_error_code(wire::status status) noexcept -> error_code;

/// How to connect.
export struct connect_options {
  std::string               scope_{"default"};                  ///< The principal's scope (`wire::valid_scope`).
  std::string               client_{"centurion-engine-client"}; ///< The client's name, for the daemon's logs.
  std::chrono::milliseconds timeout_{std::chrono::seconds{5}};  ///< How long to wait for `welcome`.
};

/// How a followed stream ended.
export struct follow_end {
  wire::end_reason reason_{wire::end_reason::terminal}; ///< Why.
  std::uint64_t    cursor_{};                           ///< The last sequence received: where to resume.
};

/// One connection to a daemon. Move-only; destruction closes it.
export class connection {
  int                _descriptor{-1};
  wire::frame_reader _reader;
  wire::welcome      _welcome{};
  std::uint64_t      _next_id{1};

  explicit connection(int descriptor);
  auto send(wire::client_message const& message) -> std::expected<void, error>;
  auto receive(std::chrono::steady_clock::time_point deadline) -> std::expected<wire::server_message, error>;

public:
  /// Connects to @p socket and handshakes.
  /// @param socket The daemon's socket, such as `transport::socket_path(database)`.
  /// @param options The scope, the client's name and the handshake's timeout.
  /// @return The connection; `connect` when nothing listens; `unsupported` when no protocol version is shared; or
  ///         `invalid`, `protocol`, `closed` or `timeout`.
  [[nodiscard]] static auto open(std::filesystem::path const& socket, connect_options const& options = {})
      -> std::expected<connection, error>;

  /// Closes the connection.
  ~connection();
  /// Moves a connection.
  /// @param other The connection to move from.
  connection(connection&& other) noexcept;
  /// Moves a connection.
  /// @param other The connection to move from.
  /// @return This connection.
  auto operator=(connection&& other) noexcept -> connection&;
  connection(connection const&)                    = delete;
  auto operator=(connection const&) -> connection& = delete;

  /// Returns the daemon's `welcome`: the protocol, its principal for this connection, its operations and limits.
  /// @return The welcome.
  [[nodiscard]] auto welcome() const noexcept -> wire::welcome const&;

  /// Calls a unary operation.
  /// @param op The operation, such as `run.get`.
  /// @param args_json Its args, a JSON object.
  /// @param timeout How long to wait for the response.
  /// @return The result's JSON, or the daemon's refusal as its code, or a connection error.
  auto call(std::string_view op, std::string_view args_json = "{}", std::chrono::milliseconds timeout = std::chrono::seconds{30})
      -> std::expected<std::string, error>;

  /// Follows a run (`run.follow`): calls @p on_event with each event's JSON, in sequence order, until the stream ends.
  /// @param run_id The run.
  /// @param after_sequence The cursor: events after this sequence.
  /// @param until_settled Whether the stream ends once the run is settled.
  /// @param on_event Called with each event's JSON; returning false cancels the stream.
  /// @param timeout The longest wait for the next message.
  /// @return How the stream ended and its cursor, or the daemon's refusal (`not_found` for a run this principal
  ///         doesn't own), or a connection error.
  auto follow(std::string_view run_id, std::uint64_t after_sequence, bool until_settled,
              std::function<bool(std::string_view event_json)> const& on_event,
              std::chrono::milliseconds timeout = std::chrono::minutes{10}) -> std::expected<follow_end, error>;
};

} // namespace centurion::engine::client
