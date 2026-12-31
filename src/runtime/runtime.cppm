/// @file
/// @brief The engine's minimal runtime: one process that owns a database and runs workflows in it.
///
/// Opens and migrates the store, builds the repositories, registers the Lua evaluators (and a consumer's
/// extensions, when it supplies them), recovers interrupted work, and runs the scheduler's loop
/// until stopped. There is no daemon, transport or console: a consumer or the
/// `centurion-workflow` CLI drives it in-process (extraction plan, section 3.4). Also here: installing
/// bundles from a directory, and starting bundle and script runs, which are the host-side steps a CLI
/// needs.
module;

export module centurion.engine.runtime;

import std;
import centurion.engine.capability;
import centurion.engine.error;
import centurion.engine.extension;
import centurion.engine.notify;
import centurion.engine.store;
import centurion.engine.workflow;
import centurion.engine.activity;
import centurion.engine.async;
import centurion.engine.scheduler;

namespace centurion::engine::runtime {

/// Stable classification of runtime failures.
export enum class error_code {
  open,         ///< The database could not be opened or migrated.
  registration, ///< An evaluator, activity or extension could not be registered.
  recovery,     ///< Startup recovery failed.
  execution,    ///< The scheduler or a worker failed.
  shutdown,     ///< Shutdown found a scheduler failure.
  not_found,    ///< A named run, bundle or file does not exist.
  invalid,      ///< A request or bundle is malformed.
  refused,      ///< A request was refused durably; the message is `"<code>\n<message>"`.
  conflict,     ///< A request key was reused, or state changed underneath a request.
  timeout,      ///< A wait ended before the run settled.
  store,        ///< The store failed.
  read_only,    ///< A call that writes was made on a runtime that opened its database for reading only.
  schema_older, ///< A database opened for reading only has a schema older than this program's; a writable open migrates it.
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

// ---------------------------------------------------------------------------
// run budgets

/// A root run's resource budget. Each value left unset keeps the engine's compiled default (16 attempts, 4 live,
/// 1 MiB of each byte class, 30 minutes). Bounds: bytes 1 to 1 GiB, counts 1 to 65,536, deadline 1 ms to 24 h.
export struct run_budget {
  std::optional<std::uint64_t>             input_bytes_{};          ///< Canonical activity input bytes.
  std::optional<std::uint64_t>             result_bytes_{};         ///< Canonical activity result bytes.
  std::optional<std::uint64_t>             evidence_bytes_{};       ///< Canonical effect-evidence bytes.
  std::optional<std::uint64_t>             activity_concurrency_{}; ///< Live activity attempts.
  std::optional<std::uint64_t>             attempt_ceiling_{};      ///< Activity attempts admitted over the run's life.
  std::optional<std::chrono::milliseconds> run_deadline_{};         ///< How long after creation attempts are admitted.
  /// Payload bytes the run's effect log may record; empty for `store::default_effect_log_bytes`. A call
  /// whose payloads would pass it is recorded without them.
  std::optional<std::uint64_t> effect_log_bytes_{};
};

/// What a run records of its capability calls, and how long, and what its unclear once calls do.
/// Each value left empty takes the default: capture `full`, keep forever, park with no timeout.
export struct run_effects {
  std::optional<store::effect_capture>     capture_{};      ///< `full` or `metadata`.
  std::optional<std::chrono::milliseconds> retention_{};    ///< When payloads may be pruned; empty keeps them.
  std::optional<store::unclear_call>       unclear_{};      ///< `park` or `fail`.
  std::optional<std::chrono::milliseconds> park_timeout_{}; ///< How long a park waits before it fails.
};

/// Resolves a root run's effect settings from its start.
/// @param effects The start's effect settings.
/// @param budget The start's budget, for its effect log ceiling.
/// @return The settings, or `invalid` for a retention or park timeout that isn't positive.
export [[nodiscard]] auto resolve_effects(run_effects const& effects, run_budget const& budget)
    -> std::expected<store::effect_settings, error>;

/// Parses effect settings in the protocol's shape: `{"capture": "full"|"metadata", "retention_ms": N, "unclear":
/// "park"|"fail", "park_timeout_ms": N}`, every key optional.
/// @param text The JSON object.
/// @return The settings, or `invalid` naming what is wrong.
export [[nodiscard]] auto parse_effects_json(std::string_view text) -> std::expected<run_effects, error>;

/// Writes recorded capability calls as the protocol's `run.effects` and `run effects --json` give them: an array of
/// objects with `id`, `activity_id`, `attempt_id`, `position`, `capability`, `capability_version`, `implementation`,
/// `rule`, `state`, `capture`, `input_digest`, `started_at_ms`, and when present `finished_at_ms`, `reuses`, `input`,
/// `output` and `failure`.
/// @param calls The calls.
/// @return The JSON array.
export [[nodiscard]] auto effects_json(std::span<const store::capability_call> calls) -> std::string;

/// Resolves a run's budget: each value from @p invocation, else @p profile, else the compiled default, with its
/// provenance.
/// @param profile The runtime's default for the runs it starts.
/// @param invocation The start request's own.
/// @return The budget, or `invalid` naming the first value outside its bounds.
export auto resolve_budget(run_budget const& profile, run_budget const& invocation)
    -> std::expected<store::admission_budget, error>;

// ---------------------------------------------------------------------------
// the runtime

/// A Lua module a host ships to its workflows.
export struct lua_module {
  std::string name_;   ///< Dotted name: `a-z`, `0-9`, `_` and `.`, 1 to 128 characters.
  std::string source_; ///< The module's Lua source.
};

/// A host's ceiling on what a run may be granted: it sees who starts a root run and the grants requested,
/// and may refuse with a reason. The engine has no grant policy of its own.
export using grant_policy =
    std::function<std::expected<void, std::string>(std::string_view principal, std::span<const store::capability_grant> grants)>;

/// The code a start gives for one slot of its bundle's manifest: one Lua file in the form of a Lua activity, at most
/// 64 KiB. It loads no other file. The run keeps it for good, so it must hold no password.
export struct slot_code {
  std::string name_;   ///< The slot.
  std::string source_; ///< The code.
};

/// The most bundles a start may list as children, counting the children of its children.
export inline constexpr std::size_t max_listed_children = 1024;

/// A bundle the started one lists in `children`, itself or through another child.
export struct child_content {
  std::string   name_;        ///< The bundle.
  std::uint64_t version_{};   ///< The listed version.
  bool          installed_{}; ///< Whether the run could start it now: installed, not retired and open to its starter.
  /// Its content digest (`bundle_content_sha256`); empty when it is not installed, or was installed before digests
  /// were kept.
  std::string content_sha256_{};
  /// Whether its installed copy lacks one of this host's modules, or holds another under that name: a host with other
  /// modules installed it first. Its runs use what it holds, and may fail for it, until a new version is installed.
  bool kept_host_modules_{};
};

/// One attempt of a bundle's own Lua activity, as a host's stand-in is asked about it.
export struct bundle_activity_attempt {
  activity::activity_context const& context_;    ///< The claim: the run, the activity with its command key, the attempt.
  std::string_view                  name_;       ///< The name the bundle's manifest gives it.
  std::string_view                  input_json_; ///< What the workflow gave the call.
};

/// A host's stand-in for bundles' own Lua activities: the attempt's outcome, or nothing to let the bundle's code run.
/// It is asked from the threads the attempts start on, more than one at a time, and must not block for long. One that
/// throws fails the attempt with `stand_in_failed` and the exception's message.
export using bundle_activity_stand_in = std::function<std::optional<activity::execution_result>(bundle_activity_attempt const&)>;

/// What a host is asked about before a root bundle run may start.
export struct start_subject {
  std::string_view                         run_id_;         ///< The run, before it exists.
  std::string_view                         principal_;      ///< Who starts it.
  std::string_view                         bundle_name_;    ///< The bundle.
  std::uint64_t                            bundle_version_; ///< Its version.
  std::span<const store::capability_grant> grants_;         ///< The grants it would hold, blanks filled.
  std::span<const slot_code>               slots_{};        ///< The code it gives for its slots, by name.
  /// The bundle's content digest (`bundle_content_sha256`); empty when it was installed before digests were kept.
  std::string_view content_sha256_{};
  /// Every bundle it lists, also through its children, once each and by name and version; itself left out. No run of
  /// this start can start a child that is not here.
  std::span<const child_content> children_{};
  /// As `child_content::kept_host_modules_`, for the bundle itself.
  bool kept_host_modules_{};
};

/// The question a host holds a start with.
export struct start_question {
  std::string prompt_; ///< What the person is asked: 1 to 16384 bytes of UTF-8.
  /// How long an answer may take, up to a year, or empty for as long as the run's deadline. An unanswered start fails.
  std::optional<std::chrono::milliseconds> time_limit_{};
};

/// Whether a start may go ahead: none lets the run start, a question holds it, and an error refuses it as
/// `grant_refused` with that reason.
export using start_check = std::function<std::expected<std::optional<start_question>, std::string>(start_subject const& subject)>;

/// How a runtime is composed.
export struct runtime_options {
  store::options database_{}; ///< The database to own.
  /// Open the database for reading only, as `database_.read_only_` does; either one set is enough. Nothing is then
  /// migrated, recorded or configured, and every call that writes is refused with `error_code::read_only`.
  bool                                 read_only_{false};
  std::shared_ptr<extension::registry> extensions_{};                                 ///< Consumer activities, or none.
  scheduler::daemon_policy             scheduling_{};                                 ///< Limits and the fallback interval.
  std::string                          worker_id_{"centurion-workflow"};              ///< Lease owner name.
  std::chrono::milliseconds            evaluation_lease_{std::chrono::seconds{30}};   ///< How long a run evaluated here is held.
  std::chrono::milliseconds            lease_duration_{std::chrono::seconds{30}};     ///< Activity lease length.
  std::chrono::milliseconds            heartbeat_interval_{std::chrono::seconds{10}}; ///< Lease renewal delay.
  run_budget                           budget_{}; ///< The budget of the root runs it starts, where a start sets none.
  /// Host modules, frozen into every `lua-5.5-v10` or later definition installed through this runtime.
  std::vector<lua_module> lua_modules_{};
  /// The capabilities this runtime serves; a substitute registers under the name it stands in for.
  std::vector<std::shared_ptr<capability::capability>> capabilities_{};
  /// Refuses grants that a run a host starts requests, or allows them; none allows every grant.
  grant_policy grant_policy_{};
  /// Asked, after the policy, about each bundle run a host is about to start, and again before a held start is
  /// admitted. None holds nothing, and can admit no start that another host held. Neither this nor the policy is asked
  /// about a run that a run starts, a child or `workflow.start`: it gets no more than its starter holds. A script run
  /// is not asked about here.
  start_check start_check_{};
  /// How often the scheduler's thread samples the backlog gauges while telemetry is installed. The first sample
  /// is taken after the first pass; a sample happens on a pass, so a quieter scheduler samples less often.
  std::chrono::milliseconds gauge_interval_{std::chrono::seconds{15}};
  /// The pools of slots this database has, with their capacities; the engine has none of its own. With a value, opening
  /// makes them the database's pools, so the last host to open with one decides for every process on the database; a
  /// pool it leaves out is removed, and an empty list removes all. Without a value, opening leaves them as they are.
  std::optional<std::vector<store::pool_definition>> pools_{};
  /// The host's command that rewrites a bundle of the earlier form, without the folder, which a refusal of such a
  /// bundle names after it. Empty, a refusal only says to convert the bundle.
  std::string convert_command_{};
  /// Whether a start may give code for slots. Off by default: a host that turns it on approves the code before it
  /// passes it on, as its `start_check_` also sees it. Runs that already hold code run it either way.
  bool accepts_slot_code_{};
  /// Whether the code a bundle names in its manifest's `activities` may run. Off by default: that code calls the run's
  /// capabilities as it likes, within their grants. Off, a start of such a bundle is refused with
  /// `bundle_activities_refused`, and so is each such call of a child.
  bool runs_bundle_activities_{};
  /// Asked before each attempt of a bundle's own activity, in place of which it may answer; empty, the code runs. For
  /// a host that runs a workflow to try it, over a database of its own. Nothing a bundle, a start or a caller of the
  /// daemon gives can set it, and the bundle, its digest and the recorded call are the same with it. It needs
  /// `runs_bundle_activities_`.
  bundle_activity_stand_in bundle_activity_stand_in_{};
};

/// Whether a run has stopped needing the engine: it is terminal, or waits on something outside it
/// (an interaction answer, a resume, or a manual recovery).
/// @param status The run's status.
/// @return Whether it is settled.
export [[nodiscard]] auto settled(store::run_status status) noexcept -> bool;

/// @cond internal
struct internals; // The implementation unit's helpers over `runtime::state`.
/// @endcond

/// A signal to send to a run's inbox.
export struct signal_send {
  std::string                run_id_;             ///< The run.
  std::string                name_;               ///< 1 to 128 bytes of letters, digits, `.`, `:`, `_` and `-`.
  std::string                payload_json_{"{}"}; ///< Valid JSON, at most 64 KiB.
  std::string                principal_;          ///< Who sends it; must own the run.
  std::optional<std::string> lineage_ref_{};      ///< The lineage the principal acts through, or none.
  std::string                request_key_{};      ///< Idempotency key, or empty for a new one.
  /// Send only if the run's last event sequence is still this; a run that moved is `conflict`. The fence
  /// is not part of the request's digest, as for an interaction answer.
  std::optional<std::uint64_t> expected_sequence_{};
};

/// What a runtime's workers serve, as `pending_activities` and claims see it.
export struct served_activities {
  std::vector<store::served_activity> activities_; ///< Each registered type and effect class.
  std::vector<std::string>            contracts_;  ///< The contract rows it resolves.
};

/// Why a runtime is not idle, as its scheduler's thread last found it between passes.
export enum class busy_reason {
  none,        ///< Idle: nothing runnable, claimed or running, no armed timer and no posted work.
  active_work, ///< Work it serves is runnable, claimed or running, a pass just moved a run, work was posted, or no pass
               ///< has reported since the scheduler started.
  armed_timer, ///< A durable timer is armed (`workflow.sleep`, a retry backoff), however far off it is due.
};

/// A runtime's idleness: the scheduler's side of a daemon's idle check.
export struct idle_state {
  busy_reason reason_{busy_reason::active_work}; ///< Why it is not idle, or `none`.
  /// While idle, when it last became idle; idle passes since then keep it.
  std::optional<std::chrono::steady_clock::time_point> since_{};
};

/// One process's engine: a database, its repositories, the evaluators, the workers and, once started,
/// the scheduler's loop on a thread executor. Move-only; destruction stops it.
export class runtime {
  struct state;
  friend struct internals;
  std::unique_ptr<state> _state;

  explicit runtime(std::unique_ptr<state> composed);

public:
  /// Stops the scheduler if running, and closes the database.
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
  /// The Lua host surfaces `lua-5.5-v0` to `lua-5.5-v2` and `lua-5.5-v5` are always registered;
  /// `lua-5.5-v3` and `lua-5.5-v4` only when @p options supplies extensions. v5 resolves the extensions'
  /// contracts when there are any, and none otherwise. The default surface is the newest of the others.
  /// @param options The composition.
  /// @return The runtime, or an `open` or `registration` error; or `conflict`, with nothing migrated, when a migration
  ///         is pending and another process's daemon serves the database (`store::migrate`).
  [[nodiscard]] static auto open(runtime_options options) -> std::expected<runtime, error>;

  /// Recovers interrupted runs and expired activity leases. Call once before `start`.
  /// @return What recovery did, or a `recovery` error.
  auto recover() -> std::expected<recovery_summary, error>;

  /// Starts the scheduler's loop on its own thread. It runs until `stop`.
  /// @return Success, or an `execution` error.
  auto start() -> std::expected<void, error>;

  /// Stops the scheduler and waits for it, within the time its work takes to observe it.
  /// @return Success, or a `shutdown` error naming the scheduler's failure.
  auto stop() -> std::expected<void, error>;

  /// Runs @p job where it may use the runtime's connection. While the scheduler runs, the job is
  /// queued and runs on the scheduler's thread between passes, in the order jobs were posted, and a pass follows at
  /// once. Otherwise it runs now, on the calling thread. Every job runs exactly once: one posted as the scheduler
  /// stops runs after its last pass.
  ///
  /// A job must not block on anything the scheduler's thread would have to do, such as waiting for a pass: it runs
  /// on that thread. It must not throw.
  /// @param job The work, such as starting a run or applying a control.
  auto post(std::function<void()> job) -> void;

  /// Returns whether this runtime is idle, as its scheduler's thread found it after the last pass: the pass
  /// started and ran nothing, moved no run, and left no armed durable timer, and no work was posted since. Runs that
  /// wait on outside input (an interaction, a signal, a resume, a reconciliation for their owner) don't keep it busy,
  /// nor do activities no handler here serves. Safe from any thread.
  /// @return The state; `active_work` while the scheduler is not running.
  [[nodiscard]] auto idle() const -> idle_state;

  /// Returns whether the scheduler is running. Safe to ask from any thread.
  /// @return Whether it was started, is not stopped and has not ended on an error. After an error `start` fails and
  ///         `stop` returns it.
  [[nodiscard]] auto running() const noexcept -> bool;

  /// The `command` policy: runs the scheduler until @p run_id settles, then stops it if
  /// this call started it. Returns early, as `blocked`, once a pass finds this process idle with the
  /// run unsettled and no deadline inside the wait: nothing here can move it, such as an activity no
  /// handler in this process serves, or a run waiting for a resume.
  ///
  /// While the scheduler's thread runs, the wait reads nothing itself: the scheduler's thread reads the
  /// run after each pass and the wait decides from that. Only when it starts the scheduler
  /// does it read the run once first, before the thread exists.
  /// @param run_id The run.
  /// @param timeout The longest wait.
  /// @return `settled`, `blocked` (with the reason) or `timed_out`, each with the run as last read
  ///         (none when the scheduler was already running and no pass reported in time); or
  ///         `not_found`, an `execution` error if the scheduler fails, or a `store` error.
  auto run_until_settled(std::string_view run_id, std::chrono::milliseconds timeout)
      -> std::expected<scheduler::wait_report, error>;

  /// The `immediate` policy: runs passes on the calling thread until nothing more can
  /// happen now, with no thread and no sleeping. Evaluations and activities run on a manual executor
  /// the runtime keeps between calls, so work still in flight (an activity waiting on another thread)
  /// carries over to the next `drain`.
  ///
  /// With @p clock, the engine reads time from it for this call, and the manual executor's time
  /// follows it: a test steps the clock past a retry timer and drains again. Without it, the system
  /// clock is used and executor time stands still.
  /// @param clock The time source for this call, or empty.
  /// @return `quiescent`, with the next deadline and the work still in flight; or an `execution`
  ///         error when the scheduler's thread is running, or a `store` error.
  auto drain(std::function<store::timestamp()> clock = {}) -> std::expected<scheduler::wait_report, error>;

  /// Re-evaluates a run against its frozen source (or @p source), read-only.
  /// @param run_id The run.
  /// @param source Replacement source, or empty for the frozen one.
  /// @return The replay report, or an error.
  auto replay(std::string_view run_id, std::optional<std::string> source = std::nullopt)
      -> std::expected<workflow::replay_report, error>;

  /// Sends a signal to a run's inbox: queued, or delivered at once to a run waiting on its name.
  /// @param request The signal and who sends it.
  /// @return What the send did; `not_found` for a run the principal doesn't own, `invalid` for a bad name or
  ///         payload, `refused` for an ended run or a full inbox, `conflict` for a key reused for another signal or a
  ///         run that moved past `expected_sequence_`.
  auto signal(signal_send const& request) -> std::expected<store::signal_send_result, error>;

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
  /// Groups pending and retry-waiting activities, marking which this process serves: a
  /// registration for the type and effect class, and, when pinned, a contract it resolves.
  /// @param run_id Only this run's activities, or empty for every run.
  /// @return The groups, unserved first, or a `store` error.
  auto pending_activities(std::optional<std::string_view> run_id = std::nullopt)
      -> std::expected<std::vector<store::pending_activity_group>, error>;

  /// Returns what this runtime's workers serve. It is fixed once the runtime is open, so a copy taken then stays
  /// right for the runtime's life, and a reader on another connection passes it to
  /// `store::activity_repository::pending_activities`.
  /// @return The registrations and the contracts they resolve.
  [[nodiscard]] auto served() const -> served_activities;

  /// Returns the activity contracts this runtime serves from its extensions (`runtime_options::extensions_`), in process
  /// or through a remote worker's proxy: each authorized contract's qualified name, `namespace.name@version`. It is
  /// fixed once the runtime is open. A daemon digests it for `welcome`.
  /// @return The names, sorted; empty without extensions.
  [[nodiscard]] auto contract_names() const -> std::span<std::string const>;

  /// Returns the run notifier. Every history event this runtime commits is published on it as `(run_id, sequence)`,
  /// on the committing thread, which is the scheduler's while it runs. Subscribers must not block (the
  /// transport wakes its followers from it).
  /// @return The notifier; it lives as long as the runtime.
  [[nodiscard]] auto notifier() noexcept -> notify::run_notifier&;

  /// Returns the evaluator registry.
  /// @return The registry.
  [[nodiscard]] auto evaluators() noexcept -> workflow::evaluator_registry&;
  /// Returns a new UUIDv7.
  /// @return The identifier.
  [[nodiscard]] auto new_identifier() -> std::string;
  /// Returns the newest Lua host surface this runtime serves, for new scripts.
  /// @return An engine version such as `lua-5.5-v2`.
  [[nodiscard]] auto default_engine_version() const -> std::string;
  /// Returns the pools of this runtime's database: what holds and waits for slots, and slots for a caller outside a
  /// run. Use it on the scheduler's thread, as the other repositories.
  /// @return The repository.
  [[nodiscard]] auto pools() noexcept -> store::pool_repository&;
  /// Returns how long a lease lasts (`runtime_options::lease_duration_`).
  /// @return The lease.
  [[nodiscard]] auto lease_duration() const noexcept -> std::chrono::milliseconds;
  /// Returns the budget this runtime gives the root runs it starts (`runtime_options::budget_`).
  /// @return The profile budget.
  [[nodiscard]] auto budget() const noexcept -> run_budget const&;
  /// Returns the host modules (`runtime_options::lua_modules_`), sorted by name.
  /// @return The modules.
  [[nodiscard]] auto lua_modules() const noexcept -> std::span<const lua_module>;
  /// Returns the capabilities this runtime serves (`runtime_options::capabilities_`).
  /// @return The registry.
  [[nodiscard]] auto capabilities() const noexcept -> capability::registry const&;
  /// Returns the effect log.
  /// @return The repository; valid for the runtime's lifetime.
  [[nodiscard]] auto effects() noexcept -> store::effect_repository&;
  /// Returns the executor the store is used from now: the scheduler's thread while it runs, else the executor
  /// `drain` runs on the calling thread; none before either. Work that writes the store from another thread posts
  /// there, so it never interleaves with the scheduler's transactions.
  /// @return The executor, or null.
  [[nodiscard]] auto store_executor() noexcept -> async::executor*;
  /// Prepares a claimed attempt's capability calls, each recorded in the effect log: what a native handler uses to
  /// call capabilities.
  /// @param claim The attempt, as the handler received it.
  /// @param cancellation The attempt's stop token.
  /// @return The calls, holding the run's grants, or a `store` error when the grants can't be read.
  [[nodiscard]] auto attempt_calls_for(store::activity_claim const& claim, std::stop_token cancellation)
      -> std::expected<capability::attempt_calls, error>;
  /// The host's command that converts a bundle, from `runtime_options::convert_command_`.
  /// @return The command, or empty when the host names none.
  [[nodiscard]] auto convert_command() const -> std::string_view;

  /// Whether the runtime opened its database for reading only, so that every call that writes is refused.
  /// @return Whether it did.
  [[nodiscard]] auto read_only() const noexcept -> bool;

  /// Applies `runtime_options::grant_policy_` to a root run's requested grants.
  /// @param principal Who starts the run.
  /// @param grants The grants requested.
  /// @return Success, or a `refused` error whose message is `grant_refused` and the policy's reason.
  [[nodiscard]] auto admit_grants(std::string_view principal, std::span<const store::capability_grant> grants) const
      -> std::expected<void, error>;

  /// Whether the host has a `runtime_options::start_check_`.
  /// @return Whether it has one.
  [[nodiscard]] auto checks_starts() const -> bool;
  /// @return Whether bundles' own activities may run (`runtime_options::runs_bundle_activities_`).
  [[nodiscard]] auto runs_bundle_activities() const -> bool;
  /// @return Whether a start may give code for slots (`runtime_options::accepts_slot_code_`).
  [[nodiscard]] auto accepts_slot_code() const -> bool;

  /// Asks `runtime_options::start_check_`, or answers none when the host has no check.
  /// @param subject The start.
  /// @return The question to hold it with, or none; or a `refused` error, `grant_refused` and the check's reason.
  [[nodiscard]] auto check_start(start_subject const& subject) const -> std::expected<std::optional<start_question>, error>;

  /// Settles a held start. Admitting requires that the run's bundle is not retired and that the grant policy still
  /// allows its grants, and asks the start check again with them, of which only no question admits: the run becomes `pending`,
  /// and its deadline moves by the time it was held. Refusing fails the run with `grant_refused`; it never runs. The answer is
  /// recorded on the start's question, as the principal's.
  /// @param run_id The held run.
  /// @param decision Admit or refuse.
  /// @param principal Who decides; must own the run.
  /// @param request_key Idempotency key within the principal, or empty for a new one.
  /// @return The run as it now is; `not_found` for a run the principal does not own, `refused` when the start cannot
  ///         be admitted or was never held, or the time to answer has passed, or `conflict` for a key reused for
  ///         another decision.
  auto settle_start(std::string_view run_id, store::start_decision decision, std::string_view principal,
                    std::string_view request_key = {}) -> std::expected<store::workflow_run, error>;
};

// ---------------------------------------------------------------------------
// bundles (moved from Centurion's daemon)

/// A validated `bundle.json`, with the digests the host computes.
export struct bundle_manifest {
  std::string                           name_;                  ///< Bundle name.
  std::uint64_t                         version_{};             ///< Version within the name; greater than zero.
  std::string                           entry_;                 ///< Lua entry file, relative to the bundle directory.
  std::string                           source_;                ///< The entry file's bytes.
  std::string                           source_sha256_;         ///< Digest of `source_`.
  std::string                           lua_version_;           ///< Lua runtime version.
  std::string                           engine_version_;        ///< Host surface, such as `lua-5.5-v4`.
  std::string                           input_contract_json_;   ///< Canonical input contract.
  std::string                           input_contract_sha256_; ///< Digest of the contract.
  std::vector<std::string>              authorized_principals_; ///< Who may start it; empty is inert.
  std::vector<store::definition_module> modules_{};             ///< Its other `.lua` files, on `lua-5.5-v10` or later.
  std::vector<store::capability_grant>  grants_{};              ///< The grants every run started through it requests.
  std::vector<store::pool_use>          pools_{};               ///< The most its steps may take of each pool.
  std::string                           manifest_json_{};       ///< The whole manifest, compact.
  /// The content digest of the manifest and the bundle's own files (`bundle_content_sha256`), from `read_bundle`.
  std::string content_sha256_{};
};

/// The content digest of a bundle: SHA-256 over its compact manifest, its entry source and its own modules by name,
/// each preceded by its length, so that different contents give different digests. A host's modules are not part of
/// it, so a new host does not change it.
/// @param manifest_json The manifest, compact, as `bundle_manifest::manifest_json_`.
/// @param source The entry file's bytes.
/// @param modules The bundle's own modules, in any order.
/// @return 64 lowercase hexadecimal characters.
export [[nodiscard]] auto bundle_content_sha256(std::string_view manifest_json, std::string_view source,
                                                std::span<const store::definition_module> modules) -> std::string;

/// The content digest of an installed bundle.
/// @param definition The bundle's definition.
/// @param manifest_json The bundle's manifest, as installed.
/// @return The digest, or empty when it cannot be known: a bundle without a manifest, or one with modules that was
/// installed before digests were kept.
export [[nodiscard]] auto installed_content_sha256(store::workflow_definition const& definition, std::string_view manifest_json)
    -> std::string;

/// The bundles a manifest's `children` names, as names and versions: for a bundle folder, those of
/// `bundle_manifest::manifest_json_`.
/// @param manifest_json The manifest.
/// @return Them, in the order listed.
export [[nodiscard]] auto listed_children(std::string_view manifest_json) -> std::vector<std::pair<std::string, std::uint64_t>>;

// ---------------------------------------------------------------------------
// Lua modules

/// Whether an engine version loads Lua modules: `lua-5.5-v10` and later.
/// @param engine_version A host surface, such as `lua-5.5-v9`.
/// @return `true` from `lua-5.5-v10`.
export [[nodiscard]] auto loads_modules(std::string_view engine_version) -> bool;

/// Whether an engine version can call a slot: `lua-5.5-v13` and later.
/// @param engine_version A host surface.
/// @return `true` from `lua-5.5-v13`.
auto calls_slots(std::string_view engine_version) -> bool;

/// The activities a stored manifest names among the bundle's own files.
/// @param manifest_json A checked manifest.
/// @return Each entry of `activities`: its name and its module.
auto declared_activities(std::string_view manifest_json) -> std::vector<std::pair<std::string, std::string>>;

/// Whether a manifest may name activities of the bundle's own on an engine version: `lua-5.5-v15` and later. An engine
/// that does not know them does not serve those, so it leaves such a run waiting.
/// @param engine_version A host surface.
/// @return `true` from `lua-5.5-v15`.
auto takes_bundle_activities(std::string_view engine_version) -> bool;

/// Whether @p name is a valid module name: 1 to 128 characters of `a-z`, `0-9`, `_` and `.`.
/// @param name The name.
/// @return `true` when valid.
export [[nodiscard]] auto valid_module_name(std::string_view name) -> bool;

/// Reads every `.lua` file under @p directory, other than @p entry, as a module named by its relative path with `/`
/// as `.` and without `.lua` (`lib/batch.lua` is `lib.batch`).
/// @param directory The directory to read.
/// @param entry The entry file to leave out, if any.
/// @return The modules sorted by name, or an `invalid` error naming a file that can't be named or read.
export [[nodiscard]] auto read_lua_modules(std::filesystem::path const& directory, std::optional<std::filesystem::path> entry)
    -> std::expected<std::vector<store::definition_module>, error>;

/// Adds the host's modules to a definition's own.
/// @param own The definition's modules.
/// @param host The host's modules.
/// @return Both, sorted by name, or an `invalid` error when a name is in both.
export [[nodiscard]] auto with_host_modules(std::vector<store::definition_module> own, std::span<const lua_module> host)
    -> std::expected<std::vector<store::definition_module>, error>;

/// Parses a list of grants: a JSON array of `{"capability": NAME, "limits": {…}}`, where `limits` is optional and
/// defaults to `{}`. The same shape as a manifest's `needs` and the protocol's grants.
/// @param text The JSON array.
/// @return The grants, sorted by capability with canonical limits, or an `invalid` error: a bad name, limits that
/// aren't an object, an unknown key, or a capability named twice.
export [[nodiscard]] auto parse_grants_json(std::string_view text) -> std::expected<std::vector<store::capability_grant>, error>;

/// Validates a manifest against its one form, which is closed: `schema_version` 2; `name`, `version`, `entry`,
/// `lua_version`, `engine_version` and `input_contract`; `purpose` (1 to 500 characters), `requires`,
/// `output_contract`, `needs`, `pools`, `options`, `steps`, `gates`, `children`, `effects` and `slots`, each of which
/// may be empty; and optionally `authorized_principals`. Unknown keys are refused. A manifest of `schema_version` 1
/// is refused with `manifest_form`, the fields it lacks and how to convert it. The digests are left empty.
/// @param text The manifest JSON.
/// @param convert_command The host's command that converts a bundle, or empty.
/// @param folder The bundle's folder as the refusal names it after the command.
/// @return The manifest, or an `invalid` error.
export [[nodiscard]] auto parse_bundle_manifest(std::string_view text, std::string_view convert_command = {},
                                                std::string_view folder = "<folder>") -> std::expected<bundle_manifest, error>;

/// The `manifest_form` refusal of a bundle in the earlier form: that code on a line of its own, then the bundle, the
/// fields it lacks and how to convert it.
/// @param bundle The bundle as the message names it.
/// @param missing The fields it lacks.
/// @param convert_command The host's command that converts a bundle, or empty.
/// @param folder The folder named after the command.
/// @return The message.
auto earlier_form_refusal(std::string_view bundle, std::span<const std::string_view> missing, std::string_view convert_command,
                          std::string_view folder) -> std::string;

/// The fields a bundle stored without a manifest lacks.
/// @param states_pools Whether it was installed with pools, which it then has.
/// @return Their names, in the manifest's order.
auto earlier_form_fields(bool states_pools) -> std::vector<std::string_view>;

/// Checks a start's `options` against the manifest's and fills in the defaults.
/// @param manifest_json The bundle's manifest.
/// @param input_json The input, a compact JSON object.
/// @return The input the run is created with, the same one when the manifest declares no options; or why an option is
/// refused.
auto fill_options(std::string_view manifest_json, std::string_view input_json) -> std::expected<std::string, std::string>;

/// Fills the blanks of a bundle's `needs`: each `{"from_input": field}` in a grant's limits becomes the input's string,
/// or its list of 1 to 64 strings of 1 to 4096 bytes.
/// @param needs The bundle's grants, as installed.
/// @param input_json The start's input, already checked against the input contract.
/// @return The grants the run holds, or why one cannot be filled.
auto fill_blanks(std::span<const store::capability_grant> needs, std::string_view input_json)
    -> std::expected<std::vector<store::capability_grant>, std::string>;

/// Whether a manifest's `children` names a bundle.
/// @param manifest_json The manifest.
/// @param qualified_name The bundle, as `name@version`.
/// @return Whether it does.
auto lists_child(std::string_view manifest_json, std::string_view qualified_name) -> bool;

/// The versions of a bundle that a manifest's `children` names, in the order listed.
/// @param manifest_json The manifest.
/// @param name The bundle's name.
/// @return The versions, none when the name is not listed.
auto listed_versions(std::string_view manifest_json, std::string_view name) -> std::vector<std::uint64_t>;

/// Reads one bundle directory (`bundle.json` and its entry file, which must stay inside it).
/// @param directory The bundle directory.
/// @param convert_command The host's command that converts a bundle, or empty.
/// @return The manifest with source and digests, or a `not_found` or `invalid` error.
export [[nodiscard]] auto read_bundle(std::filesystem::path const& directory, std::string_view convert_command = {})
    -> std::expected<bundle_manifest, error>;

/// What installing one bundle did.
export struct installed_bundle_report {
  std::string qualified_name_; ///< `name@version`.
  std::string source_sha256_;  ///< Digest of the installed source.
  bool        reinstalled_{};  ///< An identical bundle was already installed.
  std::string content_sha256_; ///< The bundle's content digest; empty when it cannot be known.
  /// Set on a reinstall by a host whose modules differ from those the bundle was first installed with. The bundle's
  /// own files are the same, and it keeps running the first copy of the host's modules; a new version takes the new.
  bool kept_host_modules_{};
};

/// Installs and publishes one bundle that `read_bundle` read, keeping its manifest; one without it is refused. A host
/// that installs it under another name sets `name_` first. The manifest is stored as written, so its `name` stays the
/// author's, and its `children` has to hold the names the children are installed under. Installation is idempotent on
/// the whole frozen tuple.
/// @param bundles The bundle repository.
/// @param manifest The bundle.
/// @param identifiers Identifier source.
/// @param installed_at Installation time.
/// @param host_modules Host modules, added to a `lua-5.5-v10` or later bundle's own.
/// @return What installing it did, or why it was refused; the message does not name the bundle.
export auto install_bundle(store::bundle_repository& bundles, bundle_manifest manifest,
                           const std::function<std::string()>& identifiers, store::timestamp installed_at,
                           std::span<const lua_module> host_modules = {}) -> std::expected<installed_bundle_report, error>;

/// Installs and publishes a bundle directory, or every bundle directory directly under @p directory.
/// Installation is idempotent on the whole frozen tuple; a changed bundle under an installed
/// `name@version` is refused.
/// @param bundles The bundle repository.
/// @param directory A bundle directory, or a directory of them.
/// @param identifiers Identifier source.
/// @param installed_at Installation time.
/// @return One report per bundle in name order, or the first failure, naming its bundle.
/// @param host_modules Host modules, added to a `lua-5.5-v10` or later bundle's own.
/// @param convert_command The host's command that converts a bundle, or empty.
export auto install_bundles(store::bundle_repository& bundles, std::filesystem::path const& directory,
                            const std::function<std::string()>& identifiers, store::timestamp installed_at,
                            std::span<const lua_module> host_modules = {}, std::string_view convert_command = {})
    -> std::expected<std::vector<installed_bundle_report>, error>;

/// A request to start a bundle run.
export struct bundle_start {
  std::string                  name_{};            ///< Bundle name.
  std::optional<std::uint64_t> version_{};         ///< Version, or empty for the published one.
  std::string                  input_json_{"{}"};  ///< Input, a JSON object checked against the contract.
  std::string                  principal_{};       ///< Who starts it; must be authorized by the bundle.
  std::string                  request_key_{};     ///< Idempotency key within the principal.
  bool                         auto_resume_{true}; ///< Resume automatically after a restart.
  run_budget                   budget_{};          ///< This run's budget, over the runtime's.
  run_effects                  effects_{};         ///< What the run records of its capability calls.
  /// Code for slots of the bundle's manifest. The host hands in what it approved; the engine does not ask who did.
  /// Refused unless `runtime_options::accepts_slot_code_`.
  std::vector<slot_code> slots_{};
};

/// What an installed bundle would run: its content digest and every child it lists, also through them.
export struct bundle_content {
  std::string                content_sha256_;      ///< As `start_subject::content_sha256_`.
  std::vector<child_content> children_;            ///< As `start_subject::children_`.
  bool                       kept_host_modules_{}; ///< As `start_subject::kept_host_modules_`.
};

/// Reads what a start of an installed bundle by @p principal would tell the start check, without starting anything,
/// such as before answering a held start's question. A retired bundle is read too. Use it where the database may be
/// used, as the repositories.
/// @param host The runtime.
/// @param name The bundle.
/// @param version Its version.
/// @param principal Who would start it, which decides which children count as installed.
/// @return The digests; `not_found` when no such bundle is installed for @p principal; `refused` with
///         `children_too_many`; or `store`.
export [[nodiscard]] auto read_installed_content(runtime& host, std::string_view name, std::uint64_t version,
                                                 std::string_view principal) -> std::expected<bundle_content, error>;

/// Starts a bundle run with Centurion's admission rules on engine types: an unknown, unauthorized or
/// retired bundle is the same durable `not_found` refusal; the input must be a JSON object that
/// satisfies the bundle's input contract (required fields and their types, and whether other fields
/// are allowed) and whose `options` are within their bounds; the run is created with the defaults filled in. A bundle
/// installed without a manifest is refused with `manifest_form`. Refusals are recorded under the request identity and
/// replayed on retry, but for those the host sets right: a missing pool and an earlier manifest.
/// @param host The runtime.
/// @param request The start.
/// @return The created (or replayed) run, a `refused` error, or another error.
export auto start_bundle_run(runtime& host, bundle_start const& request) -> std::expected<store::workflow_run, error>;

/// Resolves child workflow references against the installed bundles, for the runtime's own worker. `name`
/// is the published version and `name@N` one version; one of the parent's root owners must be authorized for it, it
/// must not be retired, a parent with a manifest must list it in `children`, the input must meet its contract and its
/// options their bounds, and it must have a manifest unless the parent's lineage was open before bundles had them.
/// Anything else is a refusal, never an error.
/// @param bundles The installed bundles; must outlive the resolver.
/// @param workflows The runs, for the parent's owners; must outlive the resolver.
/// @return The resolver.
/// @param convert_command The host's command that converts a bundle, or empty.
auto make_child_resolver(store::bundle_repository& bundles, store::workflow_repository& workflows, std::string convert_command)
    -> workflow::child_resolver;

/// A request to run a Lua script directly, as a generated definition.
export struct script_start {
  std::string                           source_{};          ///< The script.
  std::string                           name_{};            ///< Definition name, such as the file's stem.
  std::string                           engine_version_{};  ///< Host surface, or empty for the runtime's default.
  std::string                           input_json_{"{}"};  ///< Input JSON.
  std::string                           principal_{};       ///< Owner of the run, so it can be controlled.
  bool                                  auto_resume_{true}; ///< Resume automatically after a restart.
  run_budget                            budget_{};          ///< This run's budget, over the runtime's.
  std::string                           request_key_{};     ///< Idempotency key within the principal, or empty for none.
  std::vector<store::definition_module> modules_{};         ///< The script's own modules; `lua-5.5-v10` or later.
  std::vector<store::capability_grant>  grants_{};          ///< The run's capability grants.
  run_effects                           effects_{};         ///< What the run records of its capability calls.
};

/// Evaluates a script once against an empty history, storing nothing: what the first evaluation of a
/// new run would decide. A syntax or runtime error appears as a `failed` result with its error JSON.
/// @param host The runtime (for its evaluators).
/// @param source The script.
/// @param engine_version Host surface, or empty for the runtime's default.
/// @param input_json Input JSON.
/// @return The evaluation result, or an `invalid` error for an unknown engine version.
/// @param modules The script's own modules; `lua-5.5-v10` or later. The host's are added.
export auto check_script(runtime& host, std::string_view source, std::string_view engine_version, std::string_view input_json,
                         std::vector<store::definition_module> modules = {}) -> std::expected<workflow::evaluation_result, error>;

/// Installs a script as a generated definition (reusing one with the same name, source and engine
/// version) and starts a run of it, owned directly by @p request's principal. With a request key, a retry of the
/// same start returns the first run, and the key reused for a different start is `conflict`.
/// @param host The runtime.
/// @param request The script and its input.
/// @return The created (or replayed) run, or an error.
export auto start_script_run(runtime& host, script_start const& request) -> std::expected<store::workflow_run, error>;

} // namespace centurion::engine::runtime
