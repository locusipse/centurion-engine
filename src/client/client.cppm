/// @file
/// @brief The engine daemon's C++ client: connect to a daemon's socket, handshake, call operations, follow
/// runs, serve activities as a remote worker, and start a daemon on demand and hold it, over the protocol in
/// docs/protocol.md.
///
/// A `connection` is blocking and sends one request at a time, which is all a command-line caller needs. Results are
/// the operations' JSON, as protocol.md describes them; a refused operation is an error whose code is the protocol's.
/// A `worker` is a connection registered to serve activity contracts.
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

/// How long a follow that timed out waits for the daemon to end its cancelled stream.
export inline constexpr auto stream_end_wait = std::chrono::seconds{5};

/// One connection to a daemon. Move-only; destruction closes it.
export class connection {
  int                _descriptor{-1};
  wire::frame_reader _reader;
  wire::welcome      _welcome{};
  std::uint64_t      _next_id{1};

  explicit connection(int descriptor);
  auto send(wire::client_message const& message) -> std::expected<void, error>;
  auto receive(std::chrono::steady_clock::time_point deadline) -> std::expected<wire::server_message, error>;
  /// Cancels the stream @p id and reads until the daemon ends it, at most `stream_end_wait`.
  auto end_stream(std::uint64_t id) -> void;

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
  /// @param timeout The longest wait for the next message. A follow that waits longer cancels its stream on the daemon
  ///        before it returns `timeout`, so a caller may follow again on the same connection as often as it needs.
  /// @return How the stream ended and its cursor, or the daemon's refusal (`not_found` for a run this principal
  ///         doesn't own), or a connection error.
  auto follow(std::string_view run_id, std::uint64_t after_sequence, bool until_settled,
              std::function<bool(std::string_view event_json)> const& on_event,
              std::chrono::milliseconds timeout = std::chrono::minutes{10}) -> std::expected<follow_end, error>;
};

/// The idle cooldown a client gives the daemon it starts when its caller names none: 60 seconds, the same
/// as `transport::default_idle_exit`.
export inline constexpr std::chrono::milliseconds default_idle_exit{std::chrono::seconds{60}};

/// How long a client waits for the daemon it starts to answer `hello` (`--daemon-wait`): 10 seconds.
export inline constexpr std::chrono::milliseconds default_daemon_wait{std::chrono::seconds{10}};

/// Returns the socket a daemon over @p database listens on: `<database>.sock`, as `transport::socket_path` gives it.
/// @param database The database file.
/// @return The socket's path.
export [[nodiscard]] auto daemon_socket(std::filesystem::path const& database) -> std::filesystem::path;

/// Returns the log a daemon started on demand writes to: `<database>.serve.log`.
/// @param database The database file.
/// @return The log's path.
export [[nodiscard]] auto daemon_log(std::filesystem::path const& database) -> std::filesystem::path;

/// How to join a database's daemon, starting one when none serves it (`--daemon auto`).
export struct start_options {
  std::filesystem::path database_; ///< The database the daemon serves.
  /// The daemon command: the program, then the words after the global options, such as
  /// `{"/usr/local/bin/centurion-workflow", "serve"}`. The client runs it as `<program> --database <database> <words>
  /// --idle-exit <cooldown>ms`; a bare program name is looked up on `PATH`.
  std::vector<std::string>   command_;
  std::chrono::milliseconds  idle_exit_{default_idle_exit}; ///< The started daemon's cooldown (`--idle-exit`).
  std::chrono::milliseconds  wait_{default_daemon_wait};    ///< How long to wait for a `welcome` (`--daemon-wait`).
  std::optional<std::string> server_{};    ///< The `welcome.server` to require, such as `centurion 0.2.0`; none checks none.
  std::optional<std::string> contracts_{}; ///< The `welcome.contracts` to require (`transport::contracts_digest`).
  /// The `welcome.schema` to require (`store::schema_version`); a daemon that sends none doesn't match.
  std::optional<std::uint64_t> schema_{};
  connect_options              connect_{}; ///< The scope and the client's name.
};

/// Whether the daemon behind @p joined is the one `options` asks for: its `welcome` carries `options.server_`,
/// `options.contracts_` and `options.schema_`, each checked only when given. Call it before sending anything that
/// starts or changes something on a connection made with `connection::open`.
/// @param joined The connection.
/// @param options The database, which the refusal names, and what to require.
/// @return Nothing, or `conflict` saying how to stop the daemon.
export [[nodiscard]] auto check_compatible(connection const& joined, start_options const& options) -> std::expected<void, error>;

/// Joins the daemon that serves `options.database_`, starting one on demand when none does. The kernel's daemon lock decides who
/// serves: when no process holds it and no daemon accepts, the client runs the daemon command detached (in its own session,
/// standard input from `/dev/null`, output appended to `daemon_log`), and the daemon takes the lock. Clients that race may each
/// start one; all but the one that takes the lock exit at once, and every client joins the winner. The client never takes the
/// lock and never touches the socket file. A daemon that is retiring has closed its socket, so the client waits for its lock to
/// go and starts the next.
///
/// The client then checks the daemon is compatible, with `check_compatible`: what `options` gives of `server_`,
/// `contracts_` and `schema_`, the daemon's `welcome` must carry. A mismatch is never a reason to replace the daemon.
/// @param options The database, the daemon command and the checks.
/// @return The connection; `invalid` for an empty command; `unavailable` when the command cannot run, or when no daemon
///         answered within `options.wait_`, naming the log; `conflict` for an incompatible daemon, saying how to stop
///         it; or another connection error.
export [[nodiscard]] auto start_or_join(start_options const& options) -> std::expected<connection, error>;

/// A hold on a daemon (`daemon.hold`): while it lives the daemon does not retire when idle. It owns the
/// connection it was taken on, so it lives no longer than that connection, and destroying it releases the hold
/// (`daemon.release`) and closes the connection. A client that knows a person is looking takes one; a follower that
/// only watches takes none. Move-only.
export class hold {
  connection  _connection;
  std::string _id;

  hold(connection held_on, std::string id) noexcept;

public:
  /// Takes a hold on @p held_on, which the hold then owns.
  /// @param held_on A connection to the daemon; best a connection of its own, since calls on it are one at a time.
  /// @param reason Why, which the daemon only reports (`daemon.status`), at most 256 bytes.
  /// @return The hold; `resource_exhausted` past 64 holds on the connection; `unavailable` from a retiring daemon;
  ///         `unsupported` on a read-only socket; or a connection error. On an error the connection is closed.
  [[nodiscard]] static auto take(connection held_on, std::string_view reason) -> std::expected<hold, error>;

  /// Releases the hold and closes its connection.
  ~hold();
  /// Moves a hold.
  /// @param other The hold to move from.
  hold(hold&& other) noexcept;
  /// Moves a hold, releasing the one this held.
  /// @param other The hold to move from.
  /// @return This hold.
  auto operator=(hold&& other) noexcept -> hold&;
  hold(hold const&)                    = delete;
  auto operator=(hold const&) -> hold& = delete;

  /// Returns the hold's id, as `daemon.status` lists it.
  /// @return The id, such as `hold-1`; empty for a hold moved from.
  [[nodiscard]] auto id() const noexcept -> std::string const&;

  /// Releases the hold now (`daemon.release`). The connection stays open; later calls do nothing.
  /// @return Nothing, or the daemon's refusal, or a connection error.
  auto release() -> std::expected<void, error>;
};

/// Slots of one pool.
export struct pool_use {
  std::string   pool_;    ///< The pool, as the daemon's host named it.
  std::uint32_t slots_{}; ///< How many of its slots, at least 1.
};

/// How often a caller waiting for slots asks whether it has them.
export inline constexpr std::chrono::milliseconds default_pool_poll{200};

/// Slots of a pool held from outside a run (`pool.acquire`): no more run at once than the pool has, counting the
/// activities that use it. It owns the connection it was asked on, so the slots are free once that connection ends,
/// and destroying it gives them back (`pool.release`). A process that asks while it, or a step that waits for it,
/// already holds slots of the same pool may wait for itself: name everything needed in one call. Move-only.
export class pool_slot {
  connection  _connection;
  std::string _id;

  pool_slot(connection held_on, std::string id) noexcept;

public:
  /// Asks for slots and waits, in turn behind every older request, until the caller has all of them.
  /// @param held_on A connection to the daemon, which the result then owns.
  /// @param uses The slots of each pool, taken together or not at all.
  /// @param label What holds them, which the daemon only reports (`pool.list`), at most 256 bytes.
  /// @param stop Ends the wait, giving up the place in line.
  /// @param poll How often to ask whether the slots are granted.
  /// @return The slots; `not_found` for a pool the daemon's database doesn't have, or when the request stopped
  ///         existing because a capacity fell below it; `invalid` for more slots than a capacity; `timeout` when
  ///         @p stop ended the wait; `unsupported` on a read-only socket; or a connection error. On an error the
  ///         connection is closed.
  [[nodiscard]] static auto take(connection held_on, std::vector<pool_use> const& uses, std::string_view label,
                                 std::stop_token stop = {}, std::chrono::milliseconds poll = default_pool_poll)
      -> std::expected<pool_slot, error>;

  /// Gives the slots back and closes the connection.
  ~pool_slot();
  /// Moves held slots.
  /// @param other What to move from.
  pool_slot(pool_slot&& other) noexcept;
  /// Moves held slots, giving back those this held.
  /// @param other What to move from.
  /// @return These slots.
  auto operator=(pool_slot&& other) noexcept -> pool_slot&;
  pool_slot(pool_slot const&)                    = delete;
  auto operator=(pool_slot const&) -> pool_slot& = delete;

  /// Returns the request's id, as `daemon.status` lists it.
  /// @return The id; empty once released or moved from.
  [[nodiscard]] auto id() const noexcept -> std::string const&;

  /// Asks the daemon whether the slots are still held (`pool.status`).
  /// @return Nothing while they are; `not_found` once they are not; or a connection error, after which they are not
  ///         kept either.
  auto check() -> std::expected<void, error>;

  /// Gives the slots back now (`pool.release`). The connection stays open; later calls do nothing.
  /// @return Nothing, or the daemon's refusal, or a connection error.
  auto release() -> std::expected<void, error>;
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

/// A connection registered as a remote activity worker. Calls are blocking and one at a time, so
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
