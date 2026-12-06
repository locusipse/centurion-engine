/// @file
/// @brief The engine daemon's C++ client (ADR-0014): connect to a daemon's socket, handshake, call operations, follow
/// runs, and serve activities as a remote worker, over the protocol in docs/protocol.md.
///
/// A `connection` is blocking and sends one request at a time, which is all a command-line caller needs. Results are
/// the operations' JSON, as protocol.md describes them; a refused operation is an error whose code is the protocol's.
/// A `worker` is a connection registered to serve activity contracts (ADR-0028).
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

/// The attempt a worker holds, as its claim named it. Every call about the attempt carries it.
export struct fence {
  std::string   activity_id_;        ///< The activity.
  std::string   attempt_id_;         ///< The attempt.
  std::uint64_t lease_generation_{}; ///< The lease's generation.
};

/// A record an earlier attempt of the activity published (`activity.evidence`).
export struct evidence_record {
  std::string attempt_id_;    ///< The attempt that published it.
  std::string kind_;          ///< `intent`, `checkpoint` or `evidence`.
  std::string operation_key_; ///< Its key within that attempt.
  std::string content_json_;  ///< Its content, JSON.
  bool        terminal_{};    ///< Whether it proves the effect's final outcome.
};

/// One claimed attempt.
export struct attempt {
  client::fence                fence_;      ///< What to send back with each call about it.
  std::string                  contract_;   ///< The contract, `namespace.name@version`.
  std::string                  run_id_;     ///< The run that scheduled the activity.
  std::uint64_t                number_{};   ///< 1 for the first attempt, 2 for its first retry, and so on.
  std::string                  input_json_; ///< The activity's input, JSON.
  std::vector<evidence_record> evidence_;   ///< What earlier attempts published, oldest first.
};

/// How an attempt failed (`activity.fail`).
export struct failure {
  std::string                error_class_; ///< A short class, such as `not_found`.
  std::string                message_;     ///< For people.
  bool                       retryable_{}; ///< Whether the call's retry policy may retry it.
  std::optional<std::string> error_json_;  ///< The error a workflow sees, an object; by default built from the rest.
};

/// A connection registered as a remote activity worker (ADR-0014, ADR-0028). Calls are blocking and one at a time, so
/// a worker heartbeats between steps of its work, within every `lease()`, and claims with a wait shorter than that
/// while it holds attempts. Move-only; destruction closes the connection, and the daemon gives up what it held.
export class worker {
  connection                _connection;
  std::chrono::milliseconds _lease{};

  worker(connection opened, std::chrono::milliseconds lease) noexcept;

public:
  /// Connects to @p socket, handshakes and registers (`worker.register`).
  /// @param socket The daemon's socket.
  /// @param name A name for the daemon's logs.
  /// @param contracts The contracts it serves, each one the daemon accepts (`serve --remote-contracts`).
  /// @param options The scope, the client's name and the handshake's timeout.
  /// @return The worker; `unsupported` when the daemon accepts no remote contracts; `invalid` for a contract it
  ///         doesn't accept; or a connection error.
  [[nodiscard]] static auto open(std::filesystem::path const& socket, std::string_view name,
                                 std::vector<std::string> const& contracts, connect_options const& options = {})
      -> std::expected<worker, error>;

  /// Returns how long the worker may go without a heartbeat before it loses an attempt.
  /// @return The lease.
  [[nodiscard]] auto lease() const noexcept -> std::chrono::milliseconds;

  /// Claims attempts (`activity.claim`): waits up to @p wait for work, and returns at once when some comes.
  /// @param max The most attempts to take, 1 to 64.
  /// @param wait How long to wait, at most 30 s; zero answers at once.
  /// @return The attempts, possibly none, or an error.
  auto claim(std::size_t max, std::chrono::milliseconds wait) -> std::expected<std::vector<attempt>, error>;

  /// Keeps an attempt (`activity.heartbeat`).
  /// @param held The attempt.
  /// @return Whether to stop it (a pause or cancel stopped it); `fenced` when it is no longer this worker's.
  auto heartbeat(fence const& held) -> std::expected<bool, error>;

  /// Publishes a durable record for an attempt (`activity.evidence`) and returns once it has committed.
  /// @param held The attempt.
  /// @param kind `intent`, `checkpoint` or `evidence`; an intent comes first.
  /// @param operation_key The record's key, unique within the attempt.
  /// @param content_json Its content, JSON, with nothing secret in it.
  /// @param terminal For `evidence`: whether it proves the effect's final outcome.
  /// @return Whether it repeated a record already committed; `conflict` for a second operation or other content under
  ///         a key; `fenced`.
  auto publish(fence const& held, std::string_view kind, std::string_view operation_key, std::string_view content_json,
               bool terminal = false) -> std::expected<bool, error>;

  /// Completes an attempt (`activity.complete`).
  /// @param held The attempt.
  /// @param result_json Its result, JSON matching the contract.
  /// @return Whether it repeated a completion already made; `fenced`.
  auto complete(fence const& held, std::string_view result_json) -> std::expected<bool, error>;

  /// Fails an attempt (`activity.fail`).
  /// @param held The attempt.
  /// @param why How it failed.
  /// @return Whether it repeated a failure already reported; `fenced`.
  auto fail(fence const& held, failure const& why) -> std::expected<bool, error>;
};

} // namespace centurion::engine::client
