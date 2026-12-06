/// @file
/// @brief The engine daemon's transport (ADR-0014): the daemon lock, and a Unix-socket server that speaks the protocol
/// in docs/protocol.md over a runtime.
///
/// A daemon takes the lock for its database, opens and starts a runtime, then starts a `server` over it. The server
/// accepts connections from the daemon's own uid only, handshakes, and serves protocol 1 but for the worker operations:
/// reads, follows, starts, run control and answers. A caller's principal is its scope (ADR-0027), and a principal
/// sees only the runs it owns.
///
/// Threads: one I/O thread accepts, reads and writes frames and never touches the store. Reads run on a small pool,
/// each thread with its own connection to the database, so the runtime's connection stays the scheduler's
/// (ADR-0013). Mutations are posted to the scheduler's thread (`runtime::post`). Followers are woken by the runtime's
/// run notifier, with a fallback scan for writes it can't see.
export module centurion.engine.transport;

import std;
import centurion.engine.error;
import centurion.engine.runtime;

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

/// How a server listens and serves.
export struct serve_options {
  std::filesystem::path     socket_{};                                      ///< The socket; empty means `socket_path`.
  std::size_t               max_frame_bytes_{std::size_t{8} * 1024 * 1024}; ///< Largest frame, at most 64 MiB.
  std::size_t               max_in_flight_{64};                             ///< Requests a connection may have open.
  std::size_t               read_threads_{2};                               ///< Threads, each with a read connection.
  std::size_t               follow_queue_{1024};                            ///< Unsent events before a follower lags.
  std::chrono::milliseconds follow_fallback_{std::chrono::seconds{1}};      ///< How often followers rescan anyway.
};

/// The protocol 1 operations this server serves.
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
  /// @return The server, or `invalid` (a bad option, a socket path too long or a database without a file) or `system`.
  [[nodiscard]] static auto start(runtime::runtime& host, daemon_lock const& lock, serve_options options)
      -> std::expected<server, error>;

  /// Stops serving: closes the listener and removes the socket file, ends every open stream with `shutdown` and its
  /// cursor, closes every connection, and joins the threads. Idempotent.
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
