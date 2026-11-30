/// @file
/// @brief The engine's minimal runtime: one process that owns a database and runs workflows in it.
///
/// Opens and migrates the store, builds the repositories, registers the Lua evaluators (and a consumer's
/// extensions, when it supplies them), recovers interrupted work, and runs the workflow and activity
/// supervisors until stopped. There is no daemon, transport or console: a consumer or the
/// `centurion-workflow` CLI drives it in-process (extraction plan, section 3.4). Also here: installing
/// bundles from a directory, and starting bundle and script runs, which are the host-side steps a CLI
/// needs.
module;

export module centurion.engine.runtime;

import std;
import centurion.engine.error;
import centurion.engine.extension;
import centurion.engine.store;
import centurion.engine.workflow;
import centurion.engine.activity;

namespace centurion::engine::runtime {

/// Stable classification of runtime failures.
export enum class error_code {
  open,         ///< The database could not be opened or migrated.
  registration, ///< An evaluator, activity or extension could not be registered.
  recovery,     ///< Startup recovery failed.
  execution,    ///< A supervisor or worker failed.
  shutdown,     ///< Shutdown found a supervisor failure.
  not_found,    ///< A named run, bundle or file does not exist.
  invalid,      ///< A request or bundle is malformed.
  refused,      ///< A request was refused durably; the message is `"<code>\n<message>"`.
  conflict,     ///< A request key was reused, or state changed underneath a request.
  timeout,      ///< A wait ended before the run settled.
  store,        ///< The store failed.
};

/// The runtime's classified error.
export using error = centurion::engine::error::basic_error<error_code>;

/// Returns the current UTC time at the store's millisecond resolution.
/// @return The time.
export [[nodiscard]] auto utc_now() -> store::timestamp;

// ---------------------------------------------------------------------------
// recovery and control

/// What startup recovery did to the non-terminal runs it found.
export struct recovery_summary {
  std::size_t scanned_{};     ///< Non-terminal runs examined.
  std::size_t interrupted_{}; ///< Runs found `running` and moved to `suspended`.
  std::size_t resumed_{};     ///< Suspended auto-resume runs made runnable.
  std::size_t admitted_{};    ///< Pending runs admitted as runnable.
  std::size_t runnable_{};    ///< Runs ready for evaluation afterwards.
  std::size_t deferred_{};    ///< Runs left alone: under a control intent, or not runnable.
};

/// Reopens every non-terminal run after a restart: an interrupted evaluation is suspended, an
/// auto-resume run is resumed, a pending run is admitted. Runs under a control intent are left to
/// run control. Moved from Centurion's runtime.
/// @param workflows The workflow repository.
/// @param identifiers Event identifier source.
/// @param now Clock for the recovery events.
/// @return What was done, or a store error.
export auto recover_workflows(store::workflow_repository& workflows, const std::function<std::string()>& identifiers,
                              const std::function<store::timestamp()>& now) -> std::expected<recovery_summary, store::error>;

/// Applies durable pause and cancel intents to live workers: stops their evaluations, cancels the
/// activities of cancelled runs, and moves paused trees to their safe point. Moved from Centurion's
/// runtime; the workflow supervisor runs it before each admission.
/// @param controls The run-control repository.
/// @param workflows The workflow worker.
/// @param activities The activity worker.
/// @param identifiers Event identifier source.
/// @param now Clock for the quiescence events.
/// @return Success, or a diagnostic.
export auto reconcile_run_controls(store::run_control_repository& controls, workflow::workflow_worker& workflows,
                                   activity::activity_worker& activities, const std::function<std::string()>& identifiers,
                                   const std::function<store::timestamp()>& now) -> std::expected<void, std::string>;

// ---------------------------------------------------------------------------
// the runtime

/// How a runtime is composed.
export struct runtime_options {
  store::options                       database_{};                                   ///< The database to own.
  std::shared_ptr<extension::registry> extensions_{};                                 ///< Consumer activities, or none.
  std::size_t                          workflow_concurrency_{4};                      ///< Simultaneous evaluations.
  std::size_t                          activity_concurrency_{4};                      ///< Simultaneous activities.
  std::chrono::milliseconds            poll_interval_{std::chrono::milliseconds{50}}; ///< Supervisor scan delay.
  std::string                          worker_id_{"centurion-workflow"};              ///< Lease owner name.
  std::chrono::milliseconds            lease_duration_{std::chrono::seconds{30}};     ///< Activity lease length.
  std::chrono::milliseconds            heartbeat_interval_{std::chrono::seconds{10}}; ///< Lease renewal delay.
};

/// Whether a run has stopped needing the engine: it is terminal, or waits on something outside it
/// (an interaction answer, a resume, or a manual recovery).
/// @param status The run's status.
/// @return Whether it is settled.
export [[nodiscard]] auto settled(store::run_status status) noexcept -> bool;

/// One process's engine: a database, its repositories, the evaluators, the workers and, once started,
/// the two supervisors on a thread executor. Move-only; destruction stops it.
export class runtime {
  struct state;
  std::unique_ptr<state> _state;

  explicit runtime(std::unique_ptr<state> composed);

public:
  /// Stops the supervisors if running, and closes the database.
  ~runtime();
  /// Moves a runtime.
  /// @param other The runtime to move from.
  runtime(runtime&& other) noexcept;
  /// Moves a runtime.
  /// @param other The runtime to move from.
  /// @return This runtime.
  auto operator=(runtime&& other) noexcept -> runtime&;
  runtime(runtime const&)                    = delete;
  auto operator=(runtime const&) -> runtime& = delete;

  /// Opens and migrates the database and composes everything, without recovering or starting.
  /// The Lua host surfaces `lua-5.5-v0` to `lua-5.5-v2` are always registered; `lua-5.5-v3` and
  /// `lua-5.5-v4`, which resolve extension contracts, only when @p options supplies extensions.
  /// @param options The composition.
  /// @return The runtime, or an `open` or `registration` error.
  [[nodiscard]] static auto open(runtime_options options) -> std::expected<runtime, error>;

  /// Recovers interrupted runs and expired activity leases. Call once before `start`.
  /// @return What recovery did, or a `recovery` error.
  auto recover() -> std::expected<recovery_summary, error>;

  /// Starts both supervisors. They run until `stop`.
  /// @return Success, or an `execution` error.
  auto start() -> std::expected<void, error>;

  /// Stops the supervisors and waits for them, within the time their work takes to observe it.
  /// @return Success, or a `shutdown` error naming a supervisor failure.
  auto stop() -> std::expected<void, error>;

  /// Returns whether the supervisors are running.
  /// @return Whether started and not stopped.
  [[nodiscard]] auto running() const noexcept -> bool;

  /// Waits until a run is `settled`, polling the store.
  /// @param run_id The run.
  /// @param timeout How long to wait.
  /// @return The settled run, `not_found`, or `timeout` with the run still unsettled.
  auto wait_until_settled(std::string_view run_id, std::chrono::milliseconds timeout)
      -> std::expected<store::workflow_run, error>;

  /// Re-evaluates a run against its frozen source (or @p source), read-only.
  /// @param run_id The run.
  /// @param source Replacement source, or empty for the frozen one.
  /// @return The replay report, or an error.
  auto replay(std::string_view run_id, std::optional<std::string> source = std::nullopt)
      -> std::expected<workflow::replay_report, error>;

  /// Returns the database.
  /// @return The database.
  [[nodiscard]] auto database() noexcept -> store::database&;
  /// Returns the workflow repository.
  /// @return The repository.
  [[nodiscard]] auto workflows() noexcept -> store::workflow_repository&;
  /// Returns the activity repository.
  /// @return The repository.
  [[nodiscard]] auto activities() noexcept -> store::activity_repository&;
  /// Returns the run-control repository.
  /// @return The repository.
  [[nodiscard]] auto controls() noexcept -> store::run_control_repository&;
  /// Returns the interaction repository.
  /// @return The repository.
  [[nodiscard]] auto interactions() noexcept -> store::interaction_repository&;
  /// Returns the bundle repository.
  /// @return The repository.
  [[nodiscard]] auto bundles() noexcept -> store::bundle_repository&;
  /// Returns the evaluator registry.
  /// @return The registry.
  [[nodiscard]] auto evaluators() noexcept -> workflow::evaluator_registry&;
  /// Returns a new UUIDv7.
  /// @return The identifier.
  [[nodiscard]] auto new_identifier() -> std::string;
  /// Returns the newest Lua host surface this runtime serves, for new scripts.
  /// @return An engine version such as `lua-5.5-v2`.
  [[nodiscard]] auto default_engine_version() const -> std::string;
};

// ---------------------------------------------------------------------------
// bundles (moved from Centurion's daemon, ADR-0055)

/// A validated `bundle.json`, with the digests the host computes.
export struct bundle_manifest {
  std::string              name_;                  ///< Bundle name.
  std::uint64_t            version_{};             ///< Version within the name; greater than zero.
  std::string              entry_;                 ///< Lua entry file, relative to the bundle directory.
  std::string              source_;                ///< The entry file's bytes.
  std::string              source_sha256_;         ///< Digest of `source_`.
  std::string              lua_version_;           ///< Lua runtime version.
  std::string              engine_version_;        ///< Host surface, such as `lua-5.5-v4`.
  std::string              input_contract_json_;   ///< Canonical input contract.
  std::string              input_contract_sha256_; ///< Digest of the contract.
  std::vector<std::string> authorized_principals_; ///< Who may start it; empty is inert.
};

/// Validates a manifest against the closed schema: `schema_version` 1, `name`, `version`,
/// `entry`, `lua_version`, `engine_version`, `input_contract`, optional `authorized_principals`;
/// unknown keys are refused. The digests are left empty.
/// @param text The manifest JSON.
/// @return The manifest, or an `invalid` error.
export [[nodiscard]] auto parse_bundle_manifest(std::string_view text) -> std::expected<bundle_manifest, error>;

/// Reads one bundle directory (`bundle.json` and its entry file, which must stay inside it).
/// @param directory The bundle directory.
/// @return The manifest with source and digests, or a `not_found` or `invalid` error.
export [[nodiscard]] auto read_bundle(std::filesystem::path const& directory) -> std::expected<bundle_manifest, error>;

/// What installing one bundle did.
export struct installed_bundle_report {
  std::string qualified_name_; ///< `name@version`.
  std::string source_sha256_;  ///< Digest of the installed source.
  bool        reinstalled_{};  ///< An identical bundle was already installed.
};

/// Installs and publishes a bundle directory, or every bundle directory directly under @p directory.
/// Installation is idempotent on the whole frozen tuple; a changed bundle under an installed
/// `name@version` is refused.
/// @param bundles The bundle repository.
/// @param directory A bundle directory, or a directory of them.
/// @param identifiers Identifier source.
/// @param installed_at Installation time.
/// @return One report per bundle in name order, or the first failure, naming its bundle.
export auto install_bundles(store::bundle_repository& bundles, std::filesystem::path const& directory,
                            const std::function<std::string()>& identifiers, store::timestamp installed_at)
    -> std::expected<std::vector<installed_bundle_report>, error>;

/// A request to start a bundle run.
export struct bundle_start {
  std::string                  name_{};            ///< Bundle name.
  std::optional<std::uint64_t> version_{};         ///< Version, or empty for the published one.
  std::string                  input_json_{"{}"};  ///< Input, a JSON object checked against the contract.
  std::string                  principal_{};       ///< Who starts it; must be authorized by the bundle.
  std::string                  request_key_{};     ///< Idempotency key within the principal.
  bool                         auto_resume_{true}; ///< Resume automatically after a restart.
};

/// Starts a bundle run with Centurion's admission rules on engine types: an unknown, unauthorized or
/// retired bundle is the same durable `not_found` refusal; the input must be a JSON object that
/// satisfies the bundle's input contract (required fields and their types, and whether other fields
/// are allowed). Refusals are recorded under the request identity and replayed on retry.
/// @param host The runtime.
/// @param request The start.
/// @return The created (or replayed) run, a `refused` error, or another error.
export auto start_bundle_run(runtime& host, bundle_start const& request) -> std::expected<store::workflow_run, error>;

/// A request to run a Lua script directly, as a generated definition.
export struct script_start {
  std::string source_{};          ///< The script.
  std::string name_{};            ///< Definition name, such as the file's stem.
  std::string engine_version_{};  ///< Host surface, or empty for the runtime's default.
  std::string input_json_{"{}"};  ///< Input JSON.
  std::string principal_{};       ///< Owner of the run, so it can be controlled.
  bool        auto_resume_{true}; ///< Resume automatically after a restart.
};

/// Evaluates a script once against an empty history, storing nothing: what the first evaluation of a
/// new run would decide. A syntax or runtime error appears as a `failed` result with its error JSON.
/// @param host The runtime (for its evaluators).
/// @param source The script.
/// @param engine_version Host surface, or empty for the runtime's default.
/// @param input_json Input JSON.
/// @return The evaluation result, or an `invalid` error for an unknown engine version.
export auto check_script(runtime& host, std::string_view source, std::string_view engine_version, std::string_view input_json)
    -> std::expected<workflow::evaluation_result, error>;

/// Installs a script as a generated definition (reusing one with the same name, source and engine
/// version) and starts a run of it, owned directly by @p request's principal.
/// @param host The runtime.
/// @param request The script and its input.
/// @return The created run, or an error.
export auto start_script_run(runtime& host, script_start const& request) -> std::expected<store::workflow_run, error>;

} // namespace centurion::engine::runtime
