/// @file
/// @brief The engine daemon's transport (ADR-0014): the daemon lock, and a Unix-socket server that speaks the protocol
/// in docs/protocol.md over a runtime.
///
/// A daemon takes the lock for its database, opens and starts a runtime, then starts a `server` over it. The server
/// accepts connections from the daemon's own uid only, handshakes, and serves protocol 1 but for the worker operations:
/// reads, follows, starts, run control and answers. A caller's principal is its scope (ADR-0027), and a principal
/// sees only the runs it owns. A consumer may add operations of its own (ADR-0098), which run in this process with the
/// caller's principal. The daemon's own operations (`daemon.status`, `daemon.stop`, `daemon.hold`, `daemon.release`,
/// ADR-0026) report it, stop it, and keep it from retiring while a client holds it.
///
/// Threads: one I/O thread accepts, reads and writes frames and never touches the store. Reads run on a small pool,
/// each thread with its own connection to the database, so the runtime's connection stays the scheduler's
/// (ADR-0013). Mutations are posted to the scheduler's thread (`runtime::post`). Followers are woken by the runtime's
/// run notifier, with a fallback scan for writes it can't see.
export module centurion.engine.transport;

import std;
import centurion.engine.async;
import centurion.engine.error;
import centurion.engine.extension;
import centurion.engine.runtime;
import centurion.engine.store;
import centurion.engine.wire;

namespace centurion::engine::transport {

/// Stable classification of transport failures.
export enum class error_code {
  conflict, ///< Another process serves the database.
  invalid,  ///< An option is out of range, or the socket path is unusable.
  system,   ///< A system call failed: the lock file, the socket, a thread.
};

/// The transport's classified error.
export using error = centurion::engine::error::basic_error<error_code>;

/// The longest socket path the platform accepts, in bytes (macOS's `sun_path` less its terminator).
export inline constexpr std::size_t max_socket_path_bytes = 103;

/// Returns the daemon lock's path for a database: `<database>.serve.lock`.
/// @param database The database file.
/// @return The lock file's path.
export [[nodiscard]] auto lock_path(std::filesystem::path const& database) -> std::filesystem::path;

/// Returns the default socket path for a database: `<database>.sock`.
/// @param database The database file.
/// @return The socket's path.
export [[nodiscard]] auto socket_path(std::filesystem::path const& database) -> std::filesystem::path;

/// The daemon lock: an exclusive `flock` on `<database>.serve.lock`, held for the daemon's life, which makes one daemon
/// per database a rule. The kernel releases it when the process exits, however it exits. The file holds the
/// holder's pid, for messages. Move-only.
export class daemon_lock {
  int                   _descriptor{-1};
  std::filesystem::path _database;

  daemon_lock(int descriptor, std::filesystem::path database) noexcept;

public:
  /// Takes the lock for @p database. A probe (`served_by`) holds the lock shared for an instant, so a busy lock is
  /// retried for a short while before it counts as held.
  /// @param database The database file.
  /// @return The lock; `conflict` naming the holder's pid when another process holds it; or `system`.
  [[nodiscard]] static auto acquire(std::filesystem::path const& database) -> std::expected<daemon_lock, error>;

  /// Releases the lock.
  ~daemon_lock();
  /// Moves a lock.
  /// @param other The lock to move from.
  daemon_lock(daemon_lock&& other) noexcept;
  /// Moves a lock.
  /// @param other The lock to move from.
  /// @return This lock.
  auto operator=(daemon_lock&& other) noexcept -> daemon_lock&;
  daemon_lock(daemon_lock const&)                    = delete;
  auto operator=(daemon_lock const&) -> daemon_lock& = delete;

  /// Returns the database this lock is for.
  /// @return The database file, as given.
  [[nodiscard]] auto database() const noexcept -> std::filesystem::path const&;
};

/// Returns whether a daemon holds @p database's lock, without taking it.
/// @param database The database file.
/// @return The holder's pid (0 when the file doesn't name one), or none when no process holds the lock.
export [[nodiscard]] auto served_by(std::filesystem::path const& database) -> std::optional<int>;

/// @cond internal
namespace detail {
class hub;
struct context_access;
} // namespace detail
/// @endcond

/// Reads a `--remote-contracts` file (ADR-0014): the activity contracts the daemon accepts from remote workers.
///
/// The file is `{"schema_version": 1, "contracts": [...]}`. Each contract has `namespace`, `name`, `version`,
/// `input_schema_digest`, `result_schema_digest` and `effect` (`pure`, `idempotent`, `reconcilable`, `at_most_once` or
/// `unsafe`), and optionally `result_nullable`, `max_concurrent_attempts` (default 1), `capabilities` (the capabilities
/// a caller must be granted, which the daemon grants) and `intent_before_effect` (ADR-0019).
/// @param file The file.
/// @return The descriptors, or `invalid` naming the first problem.
export [[nodiscard]] auto read_remote_contracts(std::filesystem::path const& file)
    -> std::expected<std::vector<extension::activity_descriptor>, error>;

/// The daemon's remote activity workers (ADR-0014, ADR-0028). Each contract is registered in an extension registry as a
/// proxy: its handler hands the attempt to a connected worker and returns the worker's result, which the in-process
/// worker settles. A contract is served only while a worker has asked for work, so with no worker its activities stay
/// pending. Create it before opening the runtime with that registry, and pass it to `server::start` in
/// `serve_options::workers_`. Copies share one hub.
export class worker_hub {
  std::shared_ptr<detail::hub> _hub;

  explicit worker_hub(std::shared_ptr<detail::hub> hub) noexcept;

  friend class server;

public:
  /// Registers and authorizes every contract in @p extensions as a proxy.
  /// @param contracts The contracts, from `read_remote_contracts`.
  /// @param extensions The registry the runtime will be opened with.
  /// @param executor Where the proxies wait; must outlive the runtime.
  /// @param lease_duration How long a worker may go without a heartbeat before it loses an attempt: the runtime's
  ///        lease duration.
  /// @return The hub, or `invalid` when a contract can't be registered.
  [[nodiscard]] static auto create(std::vector<extension::activity_descriptor> contracts, extension::registry& extensions,
                                   async::executor& executor, std::chrono::milliseconds lease_duration)
      -> std::expected<worker_hub, error>;

  /// Returns the contracts it accepts.
  /// @return Their qualified names, `namespace.name@version`.
  [[nodiscard]] auto contracts() const -> std::vector<std::string>;
};

/// What a consumer operation is (ADR-0098): where it runs, and how it answers.
export enum class operation_kind {
  read,     ///< One answer, on the read pool with a read connection. Served on a read-only socket too.
  mutation, ///< One answer, on the scheduler's thread; its args must carry `request_key`.
  stream,   ///< `event` frames, then one `end`, as `run.follow` sends them; on the read pool.
};

/// What a consumer operation's handler sees of its request (ADR-0098): the caller's principal and, for a mutation, its
/// request key and the helpers that act on the engine as that principal and no other. None of them takes a principal.
/// Valid only during the handler call (or the stream poll) it is passed to.
export class operation_context {
  std::string                 _principal;
  std::optional<std::string>  _request_key;
  runtime::runtime*           _host{};      // a mutation's runtime, on its scheduler thread; else null
  store::workflow_repository* _workflows{}; // the connection this call reads with

  operation_context(std::string principal, std::optional<std::string> request_key, runtime::runtime* host,
                    store::workflow_repository& workflows);

  friend struct detail::context_access;

public:
  /// Returns the caller's principal, as the transport derived it from the connection (ADR-0027).
  /// @return The principal.
  [[nodiscard]] auto principal() const noexcept -> std::string_view;

  /// Returns a mutation's request key, from its args.
  /// @return The key; none for a read or a stream.
  [[nodiscard]] auto request_key() const noexcept -> std::optional<std::string_view>;

  /// Reads a run the caller owns.
  /// @param run_id The run.
  /// @return The run; `not_found` when it doesn't exist or the caller doesn't own it, the same answer for both.
  [[nodiscard]] auto owned_run(std::string_view run_id) const -> std::expected<store::workflow_run, wire::failure>;

  /// Answers an interaction as the caller: the engine's `interaction.answer`, with its ownership check, request ledger
  /// and errors. A mutation only.
  /// @param interaction_id The interaction.
  /// @param answer_json The answer, a JSON value.
  /// @param request_key The request's key in the engine's request ledger (1 to 128 bytes), under the caller's
  ///        principal; the same answer under the same key replays.
  /// @param expected_sequence The run's event sequence the answer was decided on, or none.
  /// @return `interaction.answer`'s result JSON; its errors; or `unsupported` outside a mutation.
  [[nodiscard]] auto answer_interaction(std::string_view interaction_id, std::string_view answer_json,
                                        std::string_view request_key, std::optional<std::uint64_t> expected_sequence = {}) const
      -> std::expected<std::string, wire::failure>;

  /// Sends a signal to a run as the caller: the engine's `run.signal` (ADR-0097), with its ownership check, request
  /// ledger and errors. A mutation only.
  /// @param run_id The run.
  /// @param name The signal's name.
  /// @param payload_json The payload, a JSON value.
  /// @param request_key The request's key in the engine's request ledger (1 to 128 bytes), under the caller's
  ///        principal; the same send under the same key replays.
  /// @param expected_sequence The run's event sequence the send was decided on, or none.
  /// @return `run.signal`'s result JSON; its errors; or `unsupported` outside a mutation.
  [[nodiscard]] auto send_signal(std::string_view run_id, std::string_view name, std::string_view payload_json,
                                 std::string_view request_key, std::optional<std::uint64_t> expected_sequence = {}) const
      -> std::expected<std::string, wire::failure>;
};

/// A read's or a mutation's handler: the request's args (a JSON object) to its result (a JSON value) or a failure with
/// one of the protocol's codes. A read's handler may run on several pool threads at once. A thrown exception answers
/// `internal`.
export using operation_handler =
    std::function<std::expected<std::string, wire::failure>(operation_context const&, std::string_view args_json)>;

/// One poll of an open stream.
export struct stream_step {
  std::vector<std::string> events_{}; ///< Each event's data, a JSON value, sent in order.
  bool                     more_{};   ///< Poll again at once, rather than after `serve_options::follow_fallback_`.
  bool                     ended_{};  ///< Nothing more will come: the stream ends `terminal` after these events.
};

/// An open stream's poll. Called on the read pool, one call at a time, first at once and then every
/// `serve_options::follow_fallback_` (or at once after a step with `more_`). A failure ends the stream `shutdown`.
export using stream_poll = std::function<std::expected<stream_step, wire::failure>(operation_context const&)>;

/// A stream's handler: checks the args and opens the stream, returning its poll, or refuses it with a failure, which is
/// the request's response. Runs on the read pool.
export using stream_handler =
    std::function<std::expected<stream_poll, wire::failure>(operation_context const&, std::string_view args_json)>;

/// An operation a consumer serves on the engine's daemon (ADR-0098).
export struct consumer_operation {
  std::string       name_;                       ///< `<consumer>.<rest>`; the consumer's prefix is not one of the engine's.
  operation_kind    kind_{operation_kind::read}; ///< Where it runs.
  operation_handler handler_{};                  ///< A read's or a mutation's handler.
  stream_handler    stream_{};                   ///< A stream's handler.
};

/// Returns the digest `welcome.contracts` carries (ADR-0026), which a client compares with its own registry's before it
/// joins a daemon: SHA-256, as 64 lowercase hexadecimal digits, over the distinct qualified names
/// (`namespace.name@version`) in byte order, each followed by a newline. No contracts digest the empty string.
/// @param qualified_names The contracts, in any order, such as `runtime::contract_names`.
/// @return The digest.
export [[nodiscard]] auto contracts_digest(std::span<std::string const> qualified_names) -> std::string;

/// The most holds one connection may take at once (ADR-0026, "Holds").
export inline constexpr std::size_t max_holds_per_connection = 64;

/// The longest reason a hold may carry, in bytes.
export inline constexpr std::size_t max_hold_reason_bytes = 256;

/// The idle cooldown of an on-demand daemon whose command gives none (ADR-0026).
export inline constexpr std::chrono::milliseconds default_idle_exit{std::chrono::seconds{60}};

/// How long a retiring daemon lets its scheduler drain before it exits anyway (ADR-0026, "Retiring and stopping"). Work
/// still running then is abandoned: its leases expire and the next daemon's recovery takes it over.
export inline constexpr std::chrono::milliseconds retire_drain_deadline{std::chrono::seconds{10}};

/// How a server listens and serves.
export struct serve_options {
  std::filesystem::path     socket_{};                                      ///< The socket; empty means `socket_path`.
  std::size_t               max_frame_bytes_{std::size_t{8} * 1024 * 1024}; ///< Largest frame, at most 64 MiB.
  std::size_t               max_in_flight_{64};                             ///< Requests a connection may have open.
  std::size_t               read_threads_{2};                               ///< Threads, each with a read connection.
  std::size_t               follow_queue_{1024};                            ///< Unsent events before a follower lags.
  std::chrono::milliseconds follow_fallback_{std::chrono::seconds{1}};      ///< How often followers rescan anyway.
  std::optional<worker_hub> workers_{}; ///< Remote workers to serve (`worker.register` and the `activity.*` calls), or none.
  bool                      read_only_{false}; ///< Serve queries and run following only. Incompatible with a worker hub.
  std::vector<consumer_operation>
      operations_{}; ///< A consumer's own operations (ADR-0098), listed in `welcome` after the engine's.
  /// Serve `interaction.answer` and `run.signal` to socket callers (ADR-0099). When false, both are left out of
  /// `welcome` and answer `unsupported` to every caller, whatever its scope, before any store work; a consumer
  /// mutation still reaches them as its caller through `operation_context`.
  bool direct_actions_{true};
  /// Retire once idle for this long (ADR-0026): `serve --idle-exit`. Idle is a conjunction: the runtime is idle
  /// (`runtime::idle`), no request is in flight on any connection (a consumer's open stream counts as one, ADR-0098), and no
  /// client holds the daemon (`daemon.hold`); open follows and a worker's waiting claim don't count. Zero retires as soon as
  /// idle. None: a long-running daemon, which never retires by itself.
  std::optional<std::chrono::milliseconds> idle_exit_{};
  /// The daemon binary's name and version, which `welcome` and `daemon.status` report (ADR-0026), such as
  /// `centurion 0.2.0`. Empty means `centurion-engine` and the engine's version.
  std::string server_{};
};

/// The protocol 1 operations a server serves with the default options, the daemon's own (`daemon.*`, ADR-0026) last.
/// One started with `serve_options::direct_actions_` false leaves out `interaction.answer` and `run.signal`
/// (ADR-0099).
/// @return The names, as `welcome` lists them.
export [[nodiscard]] auto served_operations() -> std::span<std::string_view const>;

/// A listening server over one runtime. Move-only; destruction stops it.
export class server {
  struct state;
  std::unique_ptr<state> _state;

  explicit server(std::unique_ptr<state> started) noexcept;

public:
  /// Binds the socket and starts serving. A socket file left by a daemon that is gone is removed first, which only
  /// the lock's holder may do. The socket is made owner-only (0600).
  /// @param host The runtime; must outlive the server. Its scheduler may be started before or after.
  /// @param lock The daemon lock for @p host's database, held for the server's life.
  /// @param options Where and how to listen.
  /// @return The server, or `invalid` (a bad option, a consumer operation with a bad, reserved or repeated name or
  ///         without its handler, a socket path too long or a database without a file) or `system`.
  [[nodiscard]] static auto start(runtime::runtime& host, daemon_lock const& lock, serve_options options)
      -> std::expected<server, error>;

  /// Starts retiring (ADR-0026, steps 1 and 2), as an idle server with `serve_options::idle_exit_` does by itself: removes
  /// the socket file and closes the listener, so no new client connects; ends every open stream with `shutdown` and its
  /// cursor; and from then on answers every new request `unavailable` with `{"reason": "retiring"}` in its details.
  /// Connections stay open so they hear it. The caller then drains the runtime (`runtime::stop`, bounded by
  /// `retire_drain_deadline`), calls `stop`, and exits, which releases the lock. Returns at once; idempotent; safe from
  /// any thread.
  auto retire() -> void;

  /// Returns whether a client asked the daemon to stop with `daemon.stop` (ADR-0026). The server then retires as for
  /// `retire`, and the program that serves it drains its runtime and exits, as after an idle retirement.
  /// @return Whether a `daemon.stop` was accepted.
  [[nodiscard]] auto stop_requested() const noexcept -> bool;

  /// Returns whether the server has started retiring, by itself when idle, through `retire` or through `daemon.stop`.
  /// @return Whether the listener is closed and new requests are refused as retiring.
  [[nodiscard]] auto retiring() const noexcept -> bool;

  /// Waits until the server has started retiring, or @p timeout passes.
  /// @param timeout The longest wait.
  /// @return Whether it is retiring.
  auto wait_retiring(std::chrono::milliseconds timeout) const -> bool;

  /// Stops serving: closes the listener and removes the socket file, ends every open stream (a consumer's too) with
  /// `shutdown` and its cursor, closes every connection, and joins the threads. Idempotent.
  auto stop() -> void;

  /// Stops the server.
  ~server();
  /// Moves a server.
  /// @param other The server to move from.
  server(server&& other) noexcept;
  /// Moves a server.
  /// @param other The server to move from.
  /// @return This server.
  auto operator=(server&& other) noexcept -> server&;
  server(server const&)                    = delete;
  auto operator=(server const&) -> server& = delete;

  /// Returns the socket the server listens on.
  /// @return The path.
  [[nodiscard]] auto socket() const -> std::filesystem::path const&;
};

} // namespace centurion::engine::transport
