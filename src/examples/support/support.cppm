/// @file
/// @brief What the examples share, so each one shows its own idea: activities as plain functions, result
/// helpers, running a Lua script to settlement, and a scratch directory.
///
/// `hello-activity` registers its activity through the raw extension API; the other examples use these
/// helpers, which build the same descriptors and handlers underneath.
module;

export module centurion.engine.example.support;

import std;
import centurion.engine.activity;
import centurion.engine.async;
import centurion.engine.extension;
import centurion.engine.json;
import centurion.engine.runtime;
import centurion.engine.store;

namespace centurion::engine::example::support {

/// A successful activity result.
/// @param result_json The result, a JSON value the workflow receives as a string.
/// @return The result.
export [[nodiscard]] auto succeeded(std::string result_json) -> activity::execution_result;

/// A failed activity result, with `{"code", "message", "retryable": false}` as its error JSON. A failure
/// the workflow doesn't handle becomes the run's error.
/// @param code A stable failure class.
/// @param message What went wrong, for people.
/// @return The result.
export [[nodiscard]] auto failed(std::string code, std::string message) -> activity::execution_result;

/// One activity served by a plain function, run once per attempt on the registry's executor.
export struct function_activity {
  std::string            namespace_{};                          ///< Integration namespace, such as `example`.
  std::string            name_{};                               ///< Name within the namespace.
  store::activity_effect effect_{store::activity_effect::pure}; ///< What a repeat would do.
  std::size_t            max_concurrent_attempts_{4};           ///< Live attempts of this contract at once.
  bool                   intent_before_effect_{};               ///< `run_` publishes its intent before any effect (ADR-0019).
  std::function<activity::execution_result(activity::activity_context const&)> run_{}; ///< The work.
};

/// Registers @p activities, each at contract version 1, and authorizes them with no capabilities.
/// @param activities The activities.
/// @param on The executor their attempts run on; it must outlive every runtime given the registry.
/// @return The registry, or the first registration error.
export [[nodiscard]] auto make_registry(std::vector<function_activity> activities, async::executor& on)
    -> std::expected<std::shared_ptr<extension::registry>, extension::error>;

/// Reads one member of a JSON object.
/// @tparam Value `bool`, `std::int64_t`, `std::uint64_t`, `double` or `std::string`.
/// @param text The JSON object.
/// @param key The member's key.
/// @return The value, or empty when the text isn't an object or the member is missing or another type.
export template <typename Value> [[nodiscard]] auto member(std::string_view text, std::string_view key) -> std::optional<Value> {
  auto const document = json::document::parse(text);
  if (!document) {
    return std::nullopt;
  }
  auto found = document->at_key(key).and_then([](json::value value) { return value.get<Value>(); });
  return found ? std::optional<Value>{std::move(*found)} : std::nullopt;
}

/// Reads a text file whole.
/// @param path The file.
/// @return Its bytes, or a `not_found` error.
export [[nodiscard]] auto read_text(std::filesystem::path const& path) -> std::expected<std::string, runtime::error>;

/// A Lua file to run as a script run.
export struct script_request {
  std::filesystem::path                file_{};                            ///< The script.
  std::string                          input_json_{"{}"};                  ///< The run's input.
  std::string                          principal_{"local"};                ///< Who starts and owns the run.
  std::chrono::milliseconds            timeout_{std::chrono::seconds{30}}; ///< The longest wait for it to settle.
  std::string                          engine_version_{"lua-5.5-v5"};      ///< The Lua surface it runs on.
  std::vector<store::capability_grant> grants_{};                          ///< The capabilities the run may call (ADR-0030).
};

/// Starts @p request's script on its engine version, `lua-5.5-v5` unless it names another, and runs the engine
/// until the run settles.
/// @param host The runtime. If its scheduler isn't running, this starts it and stops it once the run
///             settles, which leaves other runs' activities still in flight to wait out their leases;
///             start the scheduler first when other runs are moving too.
/// @param request The script and its input.
/// @return The settled run, a `timeout` error when it didn't settle, or the start's error.
export [[nodiscard]] auto run_script(runtime::runtime& host, script_request const& request)
    -> std::expected<store::workflow_run, runtime::error>;

/// Runs the engine until @p run_id settles.
/// @param host The runtime. If its scheduler isn't running, this starts it and stops it once the run
///             settles; see `run_script`.
/// @param run_id The run.
/// @param timeout The longest wait.
/// @return The settled run, or a `timeout` error when it didn't settle.
export [[nodiscard]] auto settle(runtime::runtime& host, std::string_view run_id,
                                 std::chrono::milliseconds timeout = std::chrono::seconds{30})
    -> std::expected<store::workflow_run, runtime::error>;

/// A fresh temporary directory, removed with everything in it when this goes out of scope.
export class scratch_directory {
  std::filesystem::path _path;

public:
  /// Creates the directory.
  /// @param prefix The start of its name.
  explicit scratch_directory(std::string_view prefix);
  /// Removes the directory.
  ~scratch_directory();
  scratch_directory(scratch_directory const&)                    = delete;
  auto operator=(scratch_directory const&) -> scratch_directory& = delete;

  /// Returns the directory.
  /// @return Its path.
  [[nodiscard]] auto path() const noexcept -> std::filesystem::path const&;
};

/// Ends the process at once, without unwinding or flushing, when the environment variable
/// `EXAMPLE_CRASH_AT` equals @p point: a stand-in for a crash or `kill -9` at that point. What was
/// committed to the database stays; nothing else does.
/// @param point The point's name.
export auto crash_point(std::string_view point) -> void;

/// The exit status `crash_point` ends the process with.
export inline constexpr int crash_status = 75;

/// A database connection of an activity's own, for publishing and reading effect evidence. The runtime's
/// repositories belong to the scheduler's thread while it runs (ADR-0013); an activity runs on another
/// thread, so it opens its own. Not movable: the repository refers to the connection.
export class evidence_connection {
  store::database            _database;
  store::activity_repository _activities;

  explicit evidence_connection(store::database database);

public:
  evidence_connection(evidence_connection const&)                    = delete;
  auto operator=(evidence_connection const&) -> evidence_connection& = delete;

  /// Opens a connection to @p path.
  /// @param path The runtime's database file.
  /// @return The connection, or the store's error.
  [[nodiscard]] static auto open(std::filesystem::path const& path)
      -> std::expected<std::unique_ptr<evidence_connection>, store::error>;

  /// Returns the activity repository over this connection.
  /// @return The repository.
  [[nodiscard]] auto activities() noexcept -> store::activity_repository&;
};

/// Returns a new UUIDv7, for evidence records published from an activity.
/// @return The identifier.
export [[nodiscard]] auto new_identifier() -> std::string;

/// Pauses, resumes or cancels a run as @p principal, the way `centurion-workflow run pause|resume|cancel`
/// does. @p caller must not be a runtime whose scheduler is running on another thread: open one of your own
/// on the same database, as another process would.
/// @param caller A runtime used only by this thread.
/// @param principal Who is acting; it must own the run.
/// @param run_id The run.
/// @param operation Pause, resume or cancel.
/// While the run moves, the scheduler can commit an event between reading the run and controlling it, and
/// the store refuses the control as a conflict; this reads again and retries, as any caller should.
/// @return The run as the control left it, or the error (a principal that doesn't own the run is refused).
export [[nodiscard]] auto control_run(runtime::runtime& caller, std::string_view principal, std::string_view run_id,
                                      store::run_control_operation operation) -> std::expected<store::workflow_run, store::error>;

/// The pending interactions of runs @p principal owns, oldest first.
/// @param caller A runtime used only by this thread (see `control_run`).
/// @param principal Who is asking.
/// @return Their summaries, or the error.
export [[nodiscard]] auto pending_interactions(runtime::runtime& caller, std::string_view principal)
    -> std::expected<std::vector<store::interaction_summary>, store::error>;

/// Answers an interaction as @p principal: commits the answer, and makes the run runnable again.
/// @param caller A runtime used only by this thread (see `control_run`).
/// @param principal Who is answering; it must own the run.
/// @param interaction_id The interaction.
/// @param answer The answer, a plain string (for an approval, `approve` or `reject`).
/// @return Nothing, or the error.
export auto answer_interaction(runtime::runtime& caller, std::string_view principal, std::string_view interaction_id,
                               std::string_view answer) -> std::expected<void, store::error>;

/// Runs an example's binary as a separate process and waits for it, for tests that crash one.
/// @param binary The binary.
/// @param arguments Its arguments; each is quoted for the shell.
/// @param crash_at The crash point to set in its environment, or none.
/// @return Its exit status, or -1 if it didn't exit normally.
export [[nodiscard]] auto run_process(std::filesystem::path const& binary, std::vector<std::string> const& arguments,
                                      std::optional<std::string_view> crash_at = std::nullopt) -> int;

/// What a finished process printed, and how it ended.
export struct process_output {
  int         status_{-1}; ///< Its exit status, or -1 if it didn't exit normally.
  std::string out_{};      ///< Its standard output.
};

/// Runs a binary as a separate process, waits for it, and returns its standard output.
/// @param binary The binary.
/// @param arguments Its arguments; each is quoted for the shell.
/// @return Its exit status and output.
export [[nodiscard]] auto capture_process(std::filesystem::path const& binary, std::vector<std::string> const& arguments)
    -> process_output;

/// A process running in the background, sent SIGTERM and waited for when this goes out of scope.
export class background_process {
  int _pid{-1};

public:
  /// Starts @p binary with @p arguments, its output discarded.
  /// @param binary The binary.
  /// @param arguments Its arguments.
  background_process(std::filesystem::path const& binary, std::vector<std::string> const& arguments);
  /// Stops the process if it still runs.
  ~background_process();
  background_process(background_process const&)                    = delete;
  auto operator=(background_process const&) -> background_process& = delete;

  /// Returns whether the process started.
  /// @return `true` once started.
  [[nodiscard]] auto started() const noexcept -> bool;
  /// Sends SIGTERM and waits for the process to exit.
  /// @return Its exit status, or -1 if it didn't exit normally or had already been stopped.
  auto stop() -> int;
};

} // namespace centurion::engine::example::support
