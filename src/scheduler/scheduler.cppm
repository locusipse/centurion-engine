/// @file
/// @brief Decides when the engine works: one ordered pass over durable work, and the loop that runs it.
///
/// A pass does, in a fixed order, everything the engine does to move runs forward: it applies run
/// controls and expires interactions, recovers expired activity leases, fires due retry timers, admits
/// pending runs, and dispatches evaluations and activities up to their limits. The order is a correctness
/// property, not a policy. When passes run is the policy: `scheduler::run` is the continuous
/// loop a daemon uses, which wakes on a commit, on a finished child, at the next deadline, or after a
/// fallback interval, and otherwise sleeps.
///
/// The scheduler borrows the repositories and workers it drives; the runtime composes them.
/// @see centurion.engine.runtime
export module centurion.engine.scheduler;

import std;
import centurion.engine.activity;
import centurion.engine.async;
import centurion.engine.error;
import centurion.engine.notify;
import centurion.engine.store;
import centurion.engine.workflow;

namespace centurion::engine::scheduler {

/// Stable classification of scheduler failures.
export enum class error_code {
  invalid_configuration, ///< A part is missing, or a limit or interval is not positive.
  store,                 ///< A durable step of a pass failed.
  child_failed,          ///< An evaluation or activity child ended with an exception.
};

/// The scheduler's classified error.
export using error = centurion::engine::error::basic_error<error_code>;

/// Returns the stable name of @p code, such as `child_failed`. A log record carries it instead of the error's message,
/// which can quote a store failure's path or statement.
/// @param code The classification.
/// @return Its name.
export [[nodiscard]] auto code_name(error_code code) noexcept -> std::string_view;

/// UTC wall-clock source for durable timestamps and deadlines.
export using clock_source = std::function<store::timestamp()>;

/// UUIDv7 source for the events a pass writes.
export using identifier_source = std::function<std::string()>;

/// What a pass works on. The scheduler borrows every pointer; the caller keeps them alive.
export struct parts {
  store::workflow_repository*    workflows_{};       ///< Runs and their history.
  store::activity_repository*    activities_{};      ///< Activities, leases and retry timers.
  store::run_control_repository* controls_{};        ///< Pause and cancel intents.
  store::interaction_repository* interactions_{};    ///< Pending interactions and their expiry.
  workflow::workflow_worker*     workflow_worker_{}; ///< Admits runs and dispatches evaluations.
  activity::activity_worker*     activity_worker_{}; ///< Dispatches activities.
  clock_source                   clock_{};           ///< The time a pass works at.
  identifier_source              identifiers_{};     ///< Event identifiers.
  notify::run_notifier*          notifier_{};        ///< Commit notifications that wake the loop, or none.
  /// Called after every lease recovery with what it did. Reconciling what recovery parks needs
  /// extension evidence, which this module must not depend on, so the runtime supplies it. Must not throw.
  std::function<void(store::activity_recovery)> after_recovery_{};
};

/// How much work may be in flight at once.
export struct limits {
  std::size_t workflows_{4};  ///< Simultaneous workflow evaluations.
  std::size_t activities_{4}; ///< Simultaneous activities.
};

/// What one pass did and found.
export struct pass_report {
  std::uint64_t                   ordinal_{};               ///< This pass's number, from 1, counted when it began.
  std::size_t                     interactions_expired_{};  ///< Pending interactions past their expiry.
  std::size_t                     leases_recovered_{};      ///< Expired leases returned to pending or parked.
  std::size_t                     evaluations_recovered_{}; ///< Runs handed back because their evaluation lease expired.
  std::size_t                     timers_fired_{};          ///< Retry timers fired.
  std::size_t                     sleeps_fired_{};          ///< Durable timers from `workflow.sleep` fired.
  std::size_t                     signal_waits_settled_{};  ///< Receives given a signal or timed out.
  std::size_t                     activities_timed_out_{};  ///< Pending or retrying activities past their timeout.
  std::size_t                     parks_expired_{};         ///< Parked activities failed at their park deadline.
  std::size_t                     admitted_{};              ///< Pending runs admitted as runnable.
  std::size_t                     children_started_{};      ///< Owned child runs started or refused.
  std::size_t                     child_groups_resolved_{}; ///< Child groups resolved, their parents woken.
  std::size_t                     children_cancelled_{};    ///< Owned children cancelled for `fail_fast` or a closing parent.
  std::size_t                     runs_closed_{};           ///< Closing runs whose outcome was written.
  std::size_t                     evaluations_started_{};   ///< Evaluations dispatched by this pass.
  std::size_t                     activities_started_{};    ///< Activities dispatched by this pass.
  std::size_t                     evaluations_in_flight_{}; ///< Evaluations running when the pass ended.
  std::size_t                     activities_in_flight_{};  ///< Activities running when the pass ended.
  std::optional<store::timestamp> next_deadline_{};         ///< The earliest timer, lease or expiry, if any.

  /// Returns whether nothing is running and this pass started nothing: no work in this process
  /// will move a run forward until a deadline passes or something outside it commits.
  /// @return Whether the process is idle.
  [[nodiscard]] auto idle() const noexcept -> bool;
};

/// The continuous policy for a long-running process: run passes until stopped, sleeping between them.
export struct daemon_policy {
  limits limits_{}; ///< Work in flight at once.
  /// The longest sleep. A sleep ends sooner on a commit in this process, a finished child or the next
  /// deadline; this bounds how long a write from another process goes unnoticed.
  std::chrono::milliseconds fallback_interval_{std::chrono::seconds{1}};
};

/// Why a wait on the engine returned.
export enum class wait_outcome {
  settled,   ///< The run finished, or waits on something outside the engine (an answer, a resume).
  blocked,   ///< Nothing in this process can move the run, and no deadline falls inside the wait.
  timed_out, ///< The wait ended with the run still moving.
  quiescent, ///< (`immediate`) Nothing is runnable now; see the next deadline and what is in flight.
};

/// What a wait on the engine found when it returned.
export struct wait_report {
  wait_outcome                       outcome_{wait_outcome::quiescent}; ///< Why it returned.
  std::optional<store::workflow_run> run_{};                            ///< The run waited on, as last read.
  std::string                        reason_{};                         ///< For `blocked`, what the run waits on, in one line.
  std::optional<store::timestamp>    next_deadline_{};                  ///< The earliest timer, lease or expiry, if any.
  std::size_t                        in_flight_{};                      ///< Evaluations and activities still running.
};

/// The sleep after a pass that leaves a deadline already past. The pass could not act on it, and sleeping
/// until it would wake the loop at once, over and over.
export inline constexpr std::chrono::milliseconds minimum_sleep{10};

/// Applies durable pause and cancel intents to live workers: stops their evaluations, cancels the
/// activities of cancelled runs, and moves paused trees to their safe point. Step 1 of every pass;
/// moved from Centurion's runtime.
/// @param controls The run-control repository.
/// @param workflows The workflow worker.
/// @param activities The activity worker.
/// @param identifiers Event identifier source.
/// @param now Clock for the quiescence events.
/// @return Success, or a diagnostic.
export auto reconcile_run_controls(store::run_control_repository& controls, workflow::workflow_worker& workflows,
                                   activity::activity_worker& activities, const std::function<std::string()>& identifiers,
                                   const std::function<store::timestamp()>& now) -> std::expected<void, std::string>;

/// Runs passes over one database's work. Children (evaluations and activities) run on the executor the
/// scheduler was created with. Move-only; a scheduler runs its loop at most once.
export class scheduler {
  struct wake_state;

  parts                                       _parts;
  std::shared_ptr<wake_state>                 _wake;
  std::unique_ptr<async::task_scope>          _children;
  std::unique_ptr<std::atomic<std::uint64_t>> _passes;
  bool                                        _started{};

  scheduler(parts borrowed, async::executor& executor);
  auto stop_children() -> async::task<std::optional<error>>;

public:
  /// Moves a scheduler before its loop starts.
  /// @param other The scheduler to move from.
  scheduler(scheduler&& other) noexcept;
  /// Moves a scheduler before its loop starts.
  /// @param other The scheduler to move from.
  /// @return This scheduler.
  auto operator=(scheduler&& other) noexcept -> scheduler&;
  scheduler(scheduler const&)                    = delete;
  auto operator=(scheduler const&) -> scheduler& = delete;
  /// Stops and joins any children still running.
  ~scheduler();

  /// Checks the parts and creates a scheduler whose children run on @p executor.
  /// @param borrowed The repositories, workers and sources, all required except `notifier_` and `after_recovery_`.
  /// @param executor The serialized executor children and the loop run on.
  /// @return The scheduler, or an `invalid_configuration` error.
  [[nodiscard]] static auto create(parts borrowed, async::executor& executor) -> std::expected<scheduler, error>;

  /// Runs one pass: reconcile run controls and expire interactions; recover expired leases; fire due
  /// timers; admit pending runs; dispatch evaluations, then activities, up to @p bounds. Children it
  /// dispatches run on the executor after the pass returns.
  /// @param bounds Work in flight at once.
  /// @return What the pass did and the next deadline, or a `store` error.
  auto pass(limits const& bounds) -> std::expected<pass_report, error>;

  /// Runs passes until the awaiting task is cancelled. Between passes it sleeps until the next
  /// deadline or @p policy's fallback interval, whichever is sooner (`minimum_sleep` for a deadline
  /// already past), or until a commit is notified or a child finishes. On cancellation it stops and drains its
  /// children; an evaluation or activity cut short stays recoverable in the store.
  /// @param policy Limits and the fallback interval.
  /// @param observer Called on the loop's executor after each pass with its report, or empty. A
  ///        `command` wait uses it to see the engine go idle. Must not throw.
  /// @return Success when cancelled, or the first `store` or `child_failed` error.
  auto run(daemon_policy policy, std::function<void(pass_report const&)> observer = {})
      -> async::task<std::expected<void, error>>;

  /// Ends the loop's current sleep, or the next one if it is mid-pass. Safe from any thread.
  auto wake() -> void;

  /// Returns how many passes have begun. A pass whose `ordinal_` is greater than a value read after
  /// a commit began after that commit, so it saw it.
  /// @return The count.
  [[nodiscard]] auto passes_begun() const noexcept -> std::uint64_t;

  /// Returns whether an evaluation or activity child has ended with an exception.
  /// @return Whether any child failed.
  [[nodiscard]] auto child_failed() const -> bool;

  /// Returns the evaluations and activities running now.
  /// @return The count.
  [[nodiscard]] auto in_flight() const noexcept -> std::size_t;
};

} // namespace centurion::engine::scheduler
