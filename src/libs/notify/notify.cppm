/**
 * @file
 * @brief Defines the process-local notifier used to wake durable run observers.
 *
 * Workflow and service layers publish best-effort change signals through this module; observers always re-read the
 * authoritative store, so missed or duplicate notifications cannot change correctness.
 * @see centurion.engine.store
 * @see centurion.engine.workflow
 */
export module centurion.engine.notify;

import std;

namespace centurion::engine::notify {

/**
 * @brief Opaque identifier for one run_notifier subscription.
 *
 * Held internally by registration to name the entry to remove on destruction.
 */
using subscription_id = std::uint64_t;

export class run_notifier;

/**
 * @brief RAII handle that keeps one subscription alive.
 *
 * Destroying or moving-from a registration removes the associated callback
 * from its parent notifier.  The notifier must outlive all registrations it
 * issued.
 */
export class registration {
  run_notifier*   _notifier{};
  subscription_id _id{};
  bool            _is_run_subscription{};
  std::string     _run_id{};

  friend class run_notifier;

  registration(run_notifier& notifier, subscription_id id, bool is_run, std::string run_id) noexcept
      : _notifier(std::addressof(notifier)), _id(id), _is_run_subscription(is_run), _run_id(std::move(run_id)) {
  }

public:
  /** @brief Construct an empty (no-op) registration. */
  registration() = default;

  /** @brief Remove the subscription from its parent notifier. */
  ~registration();

  /** @brief Registrations cannot be copied. */
  registration(const registration&) = delete;

  /** @brief Registrations cannot be copy-assigned. */
  auto operator=(const registration&) -> registration& = delete;

  /**
   * @brief Transfer subscription ownership.
   * @param other Registration whose subscription ownership transfers.
   */
  registration(registration&& other) noexcept;

  /**
   * @brief Replace this registration with another.
   * @param other Registration whose subscription ownership transfers.
   * @return This registration after replacement.
   */
  auto operator=(registration&& other) noexcept -> registration&;
};

/**
 * @brief Callback type for run event commit hints.
 *
 * Invoked on the committing thread immediately after a successful commit that
 * appended events.  Must be non-blocking and must never re-enter the store.
 *
 * @note @p run_id is valid only for the duration of the call.
 * @note This callback should not throw to signal failure.  If it does,
 *       run_notifier::publish() catches and discards the exception — see its
 *       "Exception containment" contract — so throwing is never observed by
 *       the caller of publish() and carries no delivery guarantee beyond
 *       "this invocation did not complete normally."
 */
export using hint_callback = std::function<void(std::string_view run_id, std::uint64_t sequence)>;

/**
 * @brief Per-subscription in-flight invocation guard (module-internal).
 *
 * Tracks the number of concurrent invocations of one subscriber's callback
 * that are currently executing outside the notifier mutex.  The registration
 * destructor waits on @p cv_ until @p count_ reaches zero before returning,
 * guaranteeing that no callback invocation outlives its owning registration.
 *
 * Self-unsubscribe (a subscriber destroying its own registration from within
 * its callback) is detected via a thread-local pointer in the implementation.
 * When detected, the destructor skips the wait to avoid self-deadlock; the
 * caller is responsible for ensuring any by-reference captures remain valid
 * until the callback returns normally.
 *
 * @note Not exported; only accessible within this module.
 */
struct callback_guard {
  std::mutex              mutex_;    /**< Protects the in-flight callback count. */
  std::condition_variable cv_;       /**< Wakes registration teardown when callbacks retire. */
  int                     count_{0}; /**< Number of callback invocations currently in flight. */
};

/**
 * @brief In-process, thread-safe commit-hint dispatcher with coalescing delivery.
 *
 * Subscribers receive `(run_id, last_committed_sequence)` hints immediately
 * after a commit on the committing thread.  High-water-mark coalescing means
 * that only the latest sequence is observable per run between two waiter
 * wake-ups — there are no per-subscriber queues and no slow-consumer policy.
 *
 * After quiesce() the notifier rejects further publishes to sleeping waiters
 * and all blocked wait() calls return as cancelled.
 *
 * **High-water-mark lifecycle:** `_hwm` entries are created by publish() for
 * a run only when there is genuine interest in that run: an active wait()
 * call or a subscribe_run() subscription for that exact run, or when no
 * subscribers of any kind are registered (in which case HWM is the only
 * delivery channel for a subsequent wait() call).  When at least one global
 * subscriber is present but there is no per-run interest, hints are delivered
 * exclusively via the global callback and no HWM entry is created; this
 * keeps memory bounded in long-running daemons where completed runs are
 * never revisited.  HWM entries are pruned lazily: when the last active
 * wait() exits and there are no per-run subscriptions, or when the last
 * subscribe_run() subscription is removed and no wait() calls are active.
 *
 * **Lossy-hint contract:** the cancel path in wait() may prune a HWM entry
 * that holds an unconsumed hint.  This is intentional — callers must re-read
 * committed rows from the store after any wake to obtain the current state;
 * they must not rely on a hint being delivered exactly once.
 *
 * **Callback safety:** callbacks fire synchronously on the publishing thread
 * outside the notifier mutex.  A callback that destroys a *different*
 * registration will block until any in-flight invocation of that registration's
 * callback completes before returning.  Two publishers whose callbacks each
 * destroy the other's in-flight registration would therefore deadlock.
 * Callbacks must not destroy other registrations that may be concurrently
 * in-flight.  A callback that throws is contained by publish() — the
 * exception never reaches the caller of publish() and never prevents a
 * later subscriber in the same publish() call from being invoked or from
 * having its in-flight count correctly decremented; see publish() for the
 * full exception contract.
 */
export class run_notifier {
  struct subscription {
    subscription_id                 id_;
    hint_callback                   callback_;
    std::shared_ptr<callback_guard> guard_;
  };

  mutable std::mutex                                         _mutex;
  std::condition_variable_any                                _condition;
  std::unordered_map<std::string, std::uint64_t>             _hwm;
  std::unordered_map<std::string, int>                       _waiters;
  std::vector<subscription>                                  _global;
  std::unordered_map<std::string, std::vector<subscription>> _per_run;
  subscription_id                                            _next_id{1};
  bool                                                       _quiesced{false};

  friend class registration;

  auto remove_global(subscription_id id) noexcept -> void;
  auto remove_run(const std::string& run_id, subscription_id id) noexcept -> void;

public:
  /** @brief Construct an active notifier with no subscribers. */
  run_notifier() = default;

  /** @brief Run notifiers cannot be copied. */
  run_notifier(const run_notifier&) = delete;

  /** @brief Run notifiers cannot be copy-assigned. */
  auto operator=(const run_notifier&) -> run_notifier& = delete;

  /**
   * @brief Publish a commit hint for one run.
   *
   * Updates the high-water mark for @p run_id when @p sequence exceeds the
   * stored value, fires all matching subscriber callbacks synchronously on the
   * calling thread, and wakes blocked waiters.  Does nothing when quiesced.
   *
   * **Exception containment:** if a subscriber callback throws, publish()
   * catches and discards the exception (both `std::exception` and
   * non-standard throws) before continuing to the next matching subscriber.
   * This is a deliberate contain-not-propagate choice, consistent with how
   * other user-supplied callback surfaces in this codebase are handled (see
   * `activity_worker::execute`): a misbehaving subscriber must not (a) stop
   * other subscribers or waiters from observing the hint, (b) leave its own
   * or any later subscription's in-flight invocation count permanently
   * incremented — which would wedge that subscription's registration
   * destructor and any wait() caller — or (c) propagate out of publish() into
   * its caller.  The daemon invokes publish() directly from the store's
   * post-commit hook with no exception handling of its own, so a propagating
   * exception here would corrupt that commit path; nothing observes that a
   * callback threw.
   *
   * @param run_id   Owning run identifier.
   * @param sequence Last committed event sequence for the run.
   */
  auto publish(std::string_view run_id, std::uint64_t sequence) -> void;

  /**
   * @brief Publish a commit hint for an arbitrary durable sequence key.
   * @param key Command-neutral durable stream key.
   * @param sequence Last committed sequence for the key.
   * @note Keys from different domains must be namespaced by the caller.
   */
  auto publish_key(std::string_view key, std::uint64_t sequence) -> void;

  /**
   * @brief Subscribe to hints for all runs.
   *
   * The returned registration removes the callback when it is destroyed.
   * Callbacks fire on the publishing thread and must be non-blocking.
   *
   * @param callback Invoked with (run_id, sequence) on every publish.
   * @return RAII registration that keeps the subscription alive.
   */
  auto subscribe(hint_callback callback) -> registration;

  /**
   * @brief Subscribe to hints for one specific run.
   *
   * @param run_id   Run to observe.
   * @param callback Invoked with (run_id, sequence) for matching publishes.
   * @return RAII registration that keeps the subscription alive.
   */
  auto subscribe_run(std::string_view run_id, hint_callback callback) -> registration;

  /**
   * @brief Subscribe to hints for one arbitrary durable sequence key.
   * @param key Command-neutral durable stream key.
   * @param callback Invoked with (key, sequence) for matching publishes.
   * @return RAII registration that keeps the subscription alive.
   */
  auto subscribe_key(std::string_view key, hint_callback callback) -> registration;

  /**
   * @brief Block until a hint with sequence greater than @p after_sequence arrives.
   *
   * Returns the new high-water mark when a qualifying hint is observed.
   * Returns an empty optional when the wait is cancelled (stop requested or
   * notifier quiesced).
   *
   * **Usage contract for followers:** Callers that implement a replay-then-wait
   * loop MUST call subscribe_run() for the target run BEFORE performing the
   * initial store replay and hold the returned registration across the entire
   * replay and wait session. This establishes per-run HWM tracking before any
   * publish() can fire; a commit that arrives during or immediately after the
   * replay updates the HWM and causes this method to return immediately on the
   * next call, rather than blocking.  Without the prior subscribe_run() held
   * across replay, a pre-wait hint can be lost under the high-water-mark
   * boundary: if no per-run subscription exists when publish() fires, the HWM
   * entry is not created and wait() blocks until the next independent hint,
   * even though the event was already committed.
   *
   * @param run_id         Run to wait on.
   * @param after_sequence Exclusive lower bound; wait until sequence > this.
   * @param token          Cancellation token; cancels the wait on stop request.
   * @return New high-water mark, or empty on cancellation.
   */
  [[nodiscard]] auto wait(std::string_view run_id, std::uint64_t after_sequence, std::stop_token token)
      -> std::optional<std::uint64_t>;

  /**
   * @brief Wait for an arbitrary durable sequence key to advance.
   * @param key Command-neutral durable stream key.
   * @param after_sequence Exclusive lower bound.
   * @param token Cancellation token.
   * @return New high-water mark, or empty on cancellation or quiescence.
   */
  [[nodiscard]] auto wait_key(std::string_view key, std::uint64_t after_sequence, std::stop_token token)
      -> std::optional<std::uint64_t>;

  /**
   * @brief Wait up to a bounded interval for a durable sequence key to advance.
   * @param key Command-neutral durable stream key.
   * @param after_sequence Exclusive lower bound.
   * @param token Cancellation token.
   * @param timeout Maximum wait interval; required to be positive.
   * @return New high-water mark, or empty on timeout, cancellation, or quiescence.
   */
  [[nodiscard]] auto wait_key_for(std::string_view key, std::uint64_t after_sequence, std::stop_token token,
                                  std::chrono::milliseconds timeout) -> std::optional<std::uint64_t>;

  /**
   * @brief Quiesce the notifier for shutdown.
   *
   * Wakes all blocked waiters (they observe cancellation), clears the
   * high-water-mark table, and causes future wait() calls to return immediately
   * as cancelled.  Publish calls issued after quiesce() are silently dropped.
   */
  auto quiesce() -> void;

  /**
   * @brief Return the number of runs currently tracked in the high-water-mark table.
   *
   * A run is tracked when there is at least one active wait() call or one
   * subscribe_run() subscription for it, or when no subscribers of any kind
   * are registered (in which case the HWM entry serves as the only delivery
   * channel for a subsequent wait() call).  Global subscribe() subscriptions
   * alone do not cause a run to be tracked.  Primarily for use in tests to
   * assert the bounded-memory property of the HWM table.
   *
   * @return Number of entries currently in the internal high-water-mark table.
   */
  [[nodiscard]] auto tracked_runs() const noexcept -> std::size_t;
};

/** @brief Command-neutral name for the coalescing durable-sequence hint substrate. */
export using sequence_notifier = run_notifier;

} // namespace centurion::engine::notify
