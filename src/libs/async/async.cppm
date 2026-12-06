/**
 * @file
 * @brief Defines the engine's shared structured-asynchrony primitives.
 *
 * The module exposes executors, timers, coroutine tasks, and bounded streams; daemon services and workers compose
 * these primitives while durable recovery remains the responsibility of the store and workflow layers.
 * @see centurion.engine.store
 * @see centurion.engine.workflow
 */
export module centurion.engine.async;

import std;

namespace centurion::engine::async {

/** @brief Deferred unit of executor work. */
export using work_item = std::function<void()>;

/** @brief Outcome of attempting to admit executor work. */
export enum class schedule_status {
  accepted,  /**< Executor accepted ownership of the work. */
  saturated, /**< Bounded executor capacity is currently exhausted. */
  stopped,   /**< Executor shutdown has begun. */
};

/** @brief Shared cancellation handle for one executor timer registration. */
export class timer_registration {
  std::shared_ptr<std::atomic_bool> _cancelled;

public:
  /** @brief Construct an active timer registration. */
  timer_registration();

  /**
   * @brief Mark the associated timer cancelled.
   * @return `true` only for the first cancellation request.
   */
  auto cancel() noexcept -> bool;

  /**
   * @brief Report whether cancellation was requested.
   * @return `true` after any shared registration handle cancels the timer.
   */
  [[nodiscard]] auto cancelled() const noexcept -> bool;
};

/**
 * @brief Serialized scheduling boundary used by coroutine awaiters and structured scopes.
 * @note Work submitted to one executor never overlaps another item from that executor and cannot begin before submission returns.
 */
export class executor {
public:
  /** @brief Destroy the executor interface. */
  virtual ~executor() = default;

  /**
   * @brief Attempt to queue externally admitted work without executing it inline.
   * @param work Work item consumed by this admission attempt.
   * @return Accepted, saturated, or stopped disposition.
   * @note The item cannot begin before this call returns.
   */
  virtual auto try_post(work_item work) -> schedule_status = 0;

  /**
   * @brief Queue an already-admitted continuation or fail on an invariant violation.
   * @param work Work item whose ownership transfers to the executor.
   * @pre Capacity was reserved by structured admission and shutdown has not begun.
   */
  auto post(work_item work) -> void;

  /**
   * @brief Queue work for a steady-clock deadline without executing it inline.
   * @param deadline Earliest executor time at which the work becomes runnable.
   * @param work Work item whose ownership transfers to the executor.
   * @return Shared registration that can suppress the timer before dispatch.
   * @note The item runs under the same serialization guarantee as immediate work.
   */
  virtual auto try_post_at(std::chrono::steady_clock::time_point deadline, work_item work)
      -> std::expected<timer_registration, schedule_status> = 0;

  /**
   * @brief Queue already-admitted timed work or fail on an invariant violation.
   * @param deadline Earliest executor time at which the work becomes runnable.
   * @param work Work item whose ownership transfers to the executor.
   * @return Shared registration that can suppress the timer before dispatch.
   * @pre Capacity was reserved by structured admission and shutdown has not begun.
   */
  auto post_at(std::chrono::steady_clock::time_point deadline, work_item work) -> timer_registration;

  /**
   * @brief Return this executor's current monotonic time.
   * @return Steady-clock time used to evaluate scheduled work.
   */
  [[nodiscard]] virtual auto now() const -> std::chrono::steady_clock::time_point = 0;

  /**
   * @brief Execute at most one queued work item on the calling thread.
   * @return `true` when one work item ran.
   */
  virtual auto run_one() -> bool = 0;
};

/** @brief Deterministic FIFO executor driven explicitly by its caller. */
export class manual_executor final : public executor {
  struct timed_work {
    std::chrono::steady_clock::time_point deadline_;
    std::uint64_t                         sequence_;
    timer_registration                    registration_;
    work_item                             work_;
  };

  mutable std::mutex                    _mutex;
  std::deque<work_item>                 _work;
  std::vector<timed_work>               _timers;
  std::chrono::steady_clock::time_point _now{};
  std::uint64_t                         _next_sequence{};

public:
  /** @brief Construct an empty executor. */
  manual_executor() = default;

  /** @brief Destroy an executor after its structured scopes have drained. */
  ~manual_executor() override = default;

  /** @brief Manual executors cannot be copied. */
  manual_executor(const manual_executor&) = delete;

  /** @brief Manual executors cannot be copy-assigned. */
  auto operator=(const manual_executor&) -> manual_executor& = delete;

  /**
   * @brief Append work to the FIFO without running it inline.
   * @param work Work item whose ownership transfers to the queue.
   * @return Always accepted.
   */
  auto try_post(work_item work) -> schedule_status override;

  /**
   * @brief Register work for a deterministic monotonic deadline.
   * @param deadline Earliest manual time at which the work becomes runnable.
   * @param work Work item whose ownership transfers to the timer queue.
   * @return Shared cancellation registration for the queued timer.
   */
  auto try_post_at(std::chrono::steady_clock::time_point deadline, work_item work)
      -> std::expected<timer_registration, schedule_status> override;

  /**
   * @brief Return the current manually controlled monotonic time.
   * @return Current executor time.
   */
  [[nodiscard]] auto now() const -> std::chrono::steady_clock::time_point override;

  /**
   * @brief Execute the oldest queued work item.
   * @return `true` when one work item ran.
   */
  auto run_one() -> bool override;

  /**
   * @brief Execute queued work until the FIFO becomes empty.
   * @return Number of work items executed.
   */
  auto run_until_idle() -> std::size_t;

  /**
   * @brief Move monotonic time forward and execute all newly runnable work.
   * @param target New time, which must not precede the current time.
   * @return Number of work items executed after advancing.
   */
  auto advance_to(std::chrono::steady_clock::time_point target) -> std::size_t;

  /**
   * @brief Move monotonic time forward by a non-negative duration.
   * @param duration Amount added to current executor time.
   * @return Number of work items executed after advancing.
   */
  auto advance_by(std::chrono::steady_clock::duration duration) -> std::size_t;

  /**
   * @brief Return the current queued work count.
   * @return Snapshot of pending work items.
   */
  [[nodiscard]] auto pending() const -> std::size_t;
};

/** @brief Serialized real-time executor owned by one dedicated event-loop thread. */
export class thread_executor final : public executor {
  struct timed_work {
    std::chrono::steady_clock::time_point deadline_;
    std::uint64_t                         sequence_;
    timer_registration                    registration_;
    work_item                             work_;
  };

  mutable std::mutex      _mutex;
  std::condition_variable _ready;
  std::deque<work_item>   _work;
  std::vector<timed_work> _timers;
  std::uint64_t           _next_sequence{};
  bool                    _stopping{};
  std::jthread            _thread;

  auto run(std::stop_token token) -> void;

public:
  /** @brief Start a dedicated serialized event-loop thread. */
  thread_executor();

  /** @brief Stop and join the event loop after all structured scopes drain. */
  ~thread_executor() override;

  /** @brief Thread executors cannot be copied. */
  thread_executor(const thread_executor&) = delete;

  /** @brief Thread executors cannot be copy-assigned. */
  auto operator=(const thread_executor&) -> thread_executor& = delete;

  /**
   * @brief Queue immediate work on the dedicated event-loop thread.
   * @param work Work item whose ownership transfers to the executor.
   * @return Accepted unless the executor has begun shutdown.
   * @pre The executor has not begun destruction.
   */
  auto try_post(work_item work) -> schedule_status override;

  /**
   * @brief Queue timed work on the dedicated event-loop thread.
   * @param deadline Earliest real monotonic time at which work may execute.
   * @param work Work item whose ownership transfers to the executor.
   * @return Shared cancellation registration for the timer.
   * @pre The executor has not begun destruction.
   */
  auto try_post_at(std::chrono::steady_clock::time_point deadline, work_item work)
      -> std::expected<timer_registration, schedule_status> override;

  /**
   * @brief Return the current process monotonic time.
   * @return `std::chrono::steady_clock::now()`.
   */
  [[nodiscard]] auto now() const -> std::chrono::steady_clock::time_point override;

  /**
   * @brief Decline external driving because the event-loop thread owns execution.
   * @return Always `false`.
   */
  auto run_one() -> bool override;

  /**
   * @brief Return immediate plus uncancelled timer queue depth.
   * @return Snapshot of pending executor work.
   */
  [[nodiscard]] auto pending() const -> std::size_t;
};

/** @brief Capacity and worker-count limits for synchronous blocking work. */
export struct blocking_executor_config {
  std::size_t worker_count_{4};    /**< Fixed worker count; never grows per request. */
  std::size_t queue_capacity_{64}; /**< Maximum accepted work waiting for a worker. */
};

/** @brief Fixed-size executor for bounded synchronous service and store work. */
export class blocking_executor final : public executor {
  mutable std::mutex        _mutex;
  std::condition_variable   _ready;
  std::deque<work_item>     _work;
  std::vector<std::jthread> _workers;
  std::size_t               _queue_capacity{};
  bool                      _stopping{};

  auto run(std::stop_token token) -> void;

public:
  /**
   * @brief Start a fixed number of blocking workers with bounded admission.
   * @param configuration Worker-count and queue-capacity limits.
   */
  explicit blocking_executor(blocking_executor_config configuration = {});

  /** @brief Stop admission, drain accepted work, and join every worker. */
  ~blocking_executor() override;

  blocking_executor(const blocking_executor&)                    = delete;
  auto operator=(const blocking_executor&) -> blocking_executor& = delete;

  /**
   * @brief Attempt to admit synchronous work without blocking the caller.
   * @param work Work item consumed by this admission attempt.
   * @return Accepted, saturated, or stopped disposition.
   */
  auto try_post(work_item work) -> schedule_status override;

  /**
   * @brief Timers are not supported by the blocking pool.
   * @param deadline Ignored monotonic deadline.
   * @param work Work item consumed by this admission attempt.
   * @return The stopped disposition; blocking workers do not own timers.
   */
  auto try_post_at(std::chrono::steady_clock::time_point deadline, work_item work)
      -> std::expected<timer_registration, schedule_status> override;

  [[nodiscard]] auto now() const -> std::chrono::steady_clock::time_point override;
  auto               run_one() -> bool override;
  /**
   * @brief Return the number of accepted work items waiting for a worker.
   * @return Snapshot of queued blocking work.
   */
  [[nodiscard]] auto pending() const -> std::size_t;
};

/** @brief Awaiter that defers the current coroutine through its executor. */
export class reschedule_awaitable {
public:
  /**
   * @brief Report that rescheduling always suspends.
   * @return Always `false`.
   */
  [[nodiscard]] constexpr auto await_ready() const noexcept -> bool {
    return false;
  }

  /**
   * @brief Queue the suspended continuation on its current executor.
   * @tparam Promise Coroutine promise exposing its executor.
   * @param continuation Suspended coroutine continuation.
   */
  template <typename Promise> auto await_suspend(std::coroutine_handle<Promise> continuation) const -> void {
    continuation.promise().current_executor().post([continuation] { continuation.resume(); });
  }

  /** @brief Complete rescheduling without a value. */
  constexpr auto await_resume() const noexcept -> void {
  }
};

/**
 * @brief Create an awaiter that defers continuation execution.
 * @return Executor-aware rescheduling awaiter.
 */
export constexpr auto reschedule() noexcept -> reschedule_awaitable {
  return {};
}

/** @brief Awaiter that moves the coroutine onto another executor until its next suspension. */
export class resume_on_awaitable {
  executor* _target;

public:
  /**
   * @brief Prepare a move onto @p target.
   * @param target Executor to continue on; outlives the suspension.
   */
  explicit constexpr resume_on_awaitable(executor& target) noexcept : _target(std::addressof(target)) {
  }

  /**
   * @brief Report that moving always suspends.
   * @return Always `false`.
   */
  [[nodiscard]] constexpr auto await_ready() const noexcept -> bool {
    return false;
  }

  /**
   * @brief Queue the suspended continuation on the target executor.
   * @param continuation Suspended coroutine continuation.
   */
  auto await_suspend(std::coroutine_handle<> continuation) const -> void {
    _target->post([continuation] { continuation.resume(); });
  }

  /** @brief Continue on the target executor without a value. */
  constexpr auto await_resume() const noexcept -> void {
  }
};

/**
 * @brief Continue the awaiting coroutine on @p target. Its own executor is unchanged: a later `reschedule()` returns
 * to it, and the tasks it awaits still start there.
 * @param target Executor to continue on; outlives the suspension.
 * @return The awaiter.
 */
export constexpr auto resume_on(executor& target) noexcept -> resume_on_awaitable {
  return resume_on_awaitable{target};
}

/** @brief Awaiter that reads the structured cancellation token without suspending. */
export class stop_token_awaitable {
  std::stop_token _token;

public:
  /**
   * @brief Report that promise inspection is required.
   * @return Always `false`.
   */
  [[nodiscard]] constexpr auto await_ready() const noexcept -> bool {
    return false;
  }

  /**
   * @brief Capture the cancellation token from the current task promise.
   * @tparam Promise Coroutine promise exposing its stop token.
   * @param continuation Current coroutine handle.
   * @return `false` so execution continues without suspension.
   */
  template <typename Promise> auto await_suspend(std::coroutine_handle<Promise> continuation) noexcept -> bool {
    _token = continuation.promise().stop_token();
    return false;
  }

  /**
   * @brief Return the captured structured cancellation token.
   * @return Token inherited from the owning task scope.
   */
  [[nodiscard]] auto await_resume() const noexcept -> std::stop_token {
    return _token;
  }
};

/**
 * @brief Read the current structured task's cancellation token.
 * @return Non-suspending promise-inspection awaiter.
 */
export constexpr auto current_stop_token() noexcept -> stop_token_awaitable {
  return {};
}

/** @brief Terminal outcome of a cancellation-aware live timer wait. */
export enum class wait_status {
  elapsed,   /**< The monotonic deadline won the race. */
  cancelled, /**< Structured cancellation won the race. */
};

/** @brief Executor timer awaiter with single-winner cancellation semantics. */
export class sleep_awaitable {
  struct state {
    using callback_type = std::stop_callback<std::function<void()>>;

    executor*                    executor_{};
    std::coroutine_handle<>      continuation_{};
    timer_registration           timer_;
    std::atomic_bool             completed_{};
    std::atomic_bool             cancelled_{};
    std::atomic_bool             armed_{};
    std::atomic_bool             resume_posted_{};
    std::optional<callback_type> cancellation_;

    auto post_resume() -> void;
    auto finish(bool cancelled) -> void;
    auto arm() -> void;
  };

  std::shared_ptr<state>                               _state;
  std::optional<std::chrono::steady_clock::time_point> _deadline;
  std::chrono::steady_clock::duration                  _delay{};
  std::optional<std::stop_token>                       _stop_token;

public:
  /**
   * @brief Construct a relative timer wait.
   * @param delay Non-negative duration measured from executor suspension time.
   */
  explicit sleep_awaitable(std::chrono::steady_clock::duration delay);

  /**
   * @brief Construct a relative timer wait with an explicit cancellation token.
   * @param delay Non-negative duration measured from executor suspension time.
   * @param token Cancellation token governing only this wait.
   */
  sleep_awaitable(std::chrono::steady_clock::duration delay, std::stop_token token);

  /**
   * @brief Construct an absolute timer wait.
   * @param deadline Monotonic executor deadline.
   */
  explicit sleep_awaitable(std::chrono::steady_clock::time_point deadline);

  /**
   * @brief Construct an absolute timer wait with an explicit cancellation token.
   * @param deadline Monotonic executor deadline.
   * @param token Cancellation token governing only this wait.
   */
  sleep_awaitable(std::chrono::steady_clock::time_point deadline, std::stop_token token);

  /**
   * @brief Report that even an already-due timer resumes through the executor.
   * @return Always `false`.
   */
  [[nodiscard]] constexpr auto await_ready() const noexcept -> bool {
    return false;
  }

  /**
   * @brief Register the deadline and structured cancellation race.
   * @tparam Promise Coroutine promise exposing executor and cancellation context.
   * @param continuation Suspended task continuation.
   */
  template <typename Promise> auto await_suspend(std::coroutine_handle<Promise> continuation) -> void {
    auto& target          = continuation.promise().current_executor();
    _state->executor_     = std::addressof(target);
    _state->continuation_ = continuation;
    const auto deadline   = _deadline.value_or(target.now() + _delay);
    auto       state      = _state;
    _state->timer_        = target.post_at(deadline, [state] { state->finish(false); });
    const auto token      = _stop_token.value_or(continuation.promise().stop_token());
    _state->cancellation_.emplace(token, std::function<void()>([state] { state->finish(true); }));
    state->arm();
  }

  /**
   * @brief Observe whether the deadline or cancellation won.
   * @return `elapsed` for the timer deadline or `cancelled` for a stop request.
   */
  auto await_resume() -> wait_status;
};

/**
 * @brief Suspend until a relative duration elapses or cancellation is requested.
 * @tparam Rep Duration representation type.
 * @tparam Period Duration tick period.
 * @param delay Non-negative relative delay.
 * @return Cancellation-aware executor timer awaiter.
 */
export template <typename Rep, typename Period> auto sleep_for(std::chrono::duration<Rep, Period> delay) -> sleep_awaitable {
  return sleep_awaitable(std::chrono::duration_cast<std::chrono::steady_clock::duration>(delay));
}

/**
 * @brief Suspend for a relative duration governed by an explicit cancellation token.
 * @tparam Rep Duration representation type.
 * @tparam Period Duration tick period.
 * @param delay Non-negative relative delay.
 * @param token Cancellation token governing only this wait.
 * @return Cancellation-aware executor timer awaiter.
 */
export template <typename Rep, typename Period>
auto sleep_for(std::chrono::duration<Rep, Period> delay, std::stop_token token) -> sleep_awaitable {
  return sleep_awaitable(std::chrono::duration_cast<std::chrono::steady_clock::duration>(delay), token);
}

/**
 * @brief Suspend until an absolute deadline or cancellation is requested.
 * @param deadline Monotonic executor deadline.
 * @return Cancellation-aware executor timer awaiter.
 */
export auto sleep_until(std::chrono::steady_clock::time_point deadline) -> sleep_awaitable;

/**
 * @brief Suspend until an absolute deadline governed by an explicit cancellation token.
 * @param deadline Monotonic executor deadline.
 * @param token Cancellation token governing only this wait.
 * @return Cancellation-aware executor timer awaiter.
 */
export auto sleep_until(std::chrono::steady_clock::time_point deadline, std::stop_token token) -> sleep_awaitable;

export class task_scope;

/**
 * @brief Lazy, move-only coroutine producing one typed value.
 * @tparam T Produced value type.
 */
export template <typename T> class task {
  static_assert(!std::is_void_v<T>);

public:
  /** @brief Coroutine promise carrying executor, cancellation, and result state. */
  class promise_type;

private:
  using handle_type = std::coroutine_handle<promise_type>;
  handle_type _handle{};

  explicit task(handle_type handle) noexcept : _handle(handle) {
  }

  auto start(executor& target, std::stop_token token, std::function<void(std::exception_ptr)> completion) -> bool {
    auto handle                  = std::exchange(_handle, handle_type{});
    handle.promise()._executor   = std::addressof(target);
    handle.promise()._stop_token = token;
    handle.promise()._completion = std::move(completion);
    if (target.try_post([handle] { handle.resume(); }) != schedule_status::accepted) {
      handle.destroy();
      return false;
    }
    return true;
  }

  friend class task_scope;

public:
  /** @brief Destroy an unstarted coroutine frame. */
  ~task() {
    if (_handle) {
      _handle.destroy();
    }
  }

  /**
   * @brief Move a task and its unstarted coroutine frame.
   * @param other Task whose ownership transfers.
   */
  task(task&& other) noexcept : _handle(std::exchange(other._handle, handle_type{})) {
  }

  /**
   * @brief Replace this task with another unstarted coroutine frame.
   * @param other Task whose ownership transfers.
   * @return This task after replacement.
   */
  auto operator=(task&& other) noexcept -> task& {
    if (this != std::addressof(other)) {
      if (_handle) {
        _handle.destroy();
      }
      _handle = std::exchange(other._handle, handle_type{});
    }
    return *this;
  }

  /** @brief Tasks cannot be copied. */
  task(const task&) = delete;

  /** @brief Tasks cannot be copy-assigned. */
  auto operator=(const task&) -> task& = delete;

  /** @brief Awaiter that transfers one child frame into its parent task. */
  class awaiter {
    handle_type _handle;

  public:
    /**
     * @brief Construct an awaiter owning a child coroutine frame.
     * @param handle Child frame whose ownership transfers.
     */
    explicit awaiter(handle_type handle) noexcept : _handle(handle) {
    }

    /** @brief Destroy the completed child coroutine frame. */
    ~awaiter() {
      if (_handle) {
        _handle.destroy();
      }
    }

    /** @brief Awaiters cannot be copied. */
    awaiter(const awaiter&) = delete;

    /** @brief Awaiters cannot be copy-assigned. */
    auto operator=(const awaiter&) -> awaiter& = delete;

    /**
     * @brief Move ownership of a child coroutine frame.
     * @param other Awaiter whose frame transfers.
     */
    awaiter(awaiter&& other) noexcept : _handle(std::exchange(other._handle, handle_type{})) {
    }

    /**
     * @brief Report that lazy child tasks always suspend their parent.
     * @return Always `false`.
     */
    [[nodiscard]] constexpr auto await_ready() const noexcept -> bool {
      return false;
    }

    /**
     * @brief Inherit execution context and defer the child through the executor.
     * @tparam ParentPromise Parent promise exposing executor and cancellation context.
     * @param continuation Suspended parent coroutine.
     */
    template <typename ParentPromise> auto await_suspend(std::coroutine_handle<ParentPromise> continuation) -> void {
      auto& parent          = continuation.promise();
      auto& promise         = _handle.promise();
      promise._executor     = std::addressof(parent.current_executor());
      promise._stop_token   = parent.stop_token();
      promise._continuation = continuation;
      const auto child      = _handle;
      promise._executor->post([child] { child.resume(); });
    }

    /**
     * @brief Return the child value or rethrow its captured exception.
     * @return Value produced by the child task.
     */
    auto await_resume() -> T {
      auto& promise = _handle.promise();
      if (promise._exception) {
        std::rethrow_exception(promise._exception);
      }
      return std::move(*promise._value);
    }
  };

  /**
   * @brief Transfer this task into an awaiter.
   * @return Awaiter owning the child coroutine frame.
   */
  auto operator co_await() && noexcept -> awaiter {
    return awaiter(std::exchange(_handle, handle_type{}));
  }

  /** @brief Promise implementation for a typed task. */
  class promise_type {
    executor*                               _executor{};
    std::stop_token                         _stop_token;
    std::coroutine_handle<>                 _continuation{};
    std::function<void(std::exception_ptr)> _completion;
    std::optional<T>                        _value;
    std::exception_ptr                      _exception;

    friend class task;

  public:
    /**
     * @brief Create the lazy task returned to the caller.
     * @return Task owning this promise's coroutine frame.
     */
    auto get_return_object() noexcept -> task {
      return task(handle_type::from_promise(*this));
    }

    /**
     * @brief Keep a newly created task lazy.
     * @return Initial suspension marker.
     */
    constexpr auto initial_suspend() const noexcept -> std::suspend_always {
      return {};
    }

    /** @brief Final awaiter that defers parent or scope notification. */
    class final_awaiter {
    public:
      /**
       * @brief Report that terminal notification requires suspension.
       * @return Always `false`.
       */
      [[nodiscard]] constexpr auto await_ready() const noexcept -> bool {
        return false;
      }

      /**
       * @brief Defer the parent continuation or owning-scope completion.
       * @param handle Completed task coroutine.
       */
      auto await_suspend(handle_type handle) const noexcept -> void {
        auto& promise = handle.promise();
        if (promise._continuation) {
          auto continuation = promise._continuation;
          promise._executor->post([continuation] { continuation.resume(); });
          return;
        }
        auto completion = std::move(promise._completion);
        auto exception  = promise._exception;
        promise._executor->post([handle, completion = std::move(completion), exception]() mutable {
          completion(exception);
          handle.destroy();
        });
      }

      /** @brief Leave the completed coroutine suspended for its owner to destroy. */
      constexpr auto await_resume() const noexcept -> void {
      }
    };

    /**
     * @brief Suspend at completion and notify the structured owner later.
     * @return Terminal notification awaiter.
     */
    constexpr auto final_suspend() const noexcept -> final_awaiter {
      return {};
    }

    /**
     * @brief Store the produced task value.
     * @tparam U Value type convertible to `T`.
     * @param value Value returned by the coroutine.
     */
    template <typename U>
      requires std::convertible_to<U, T>
    auto return_value(U&& value) -> void {
      _value.emplace(std::forward<U>(value));
    }

    /** @brief Capture an exception so an awaiting task or scope observes it. */
    auto unhandled_exception() noexcept -> void {
      _exception = std::current_exception();
    }

    /**
     * @brief Return the executor currently owning this task.
     * @return Executor inherited from the parent or scope.
     */
    auto current_executor() const noexcept -> executor& {
      return *_executor;
    }

    /**
     * @brief Return the cancellation token inherited from the structured scope.
     * @return Current task cancellation token.
     */
    auto stop_token() const noexcept -> std::stop_token {
      return _stop_token;
    }
  };
};

/** @brief Lazy, move-only coroutine producing no value. */
export template <> class task<void> {
public:
  /** @brief Coroutine promise carrying executor, cancellation, and completion state. */
  class promise_type;

private:
  using handle_type = std::coroutine_handle<promise_type>;
  handle_type _handle{};

  explicit task(handle_type handle) noexcept : _handle(handle) {
  }

  auto start(executor& target, std::stop_token token, std::function<void(std::exception_ptr)> completion) -> bool;

  friend class task_scope;

public:
  /** @brief Destroy an unstarted coroutine frame. */
  ~task();

  /**
   * @brief Move a task and its unstarted coroutine frame.
   * @param other Task whose ownership transfers.
   */
  task(task&& other) noexcept;

  /**
   * @brief Replace this task with another unstarted coroutine frame.
   * @param other Task whose ownership transfers.
   * @return This task after replacement.
   */
  auto operator=(task&& other) noexcept -> task&;

  /** @brief Tasks cannot be copied. */
  task(const task&) = delete;

  /** @brief Tasks cannot be copy-assigned. */
  auto operator=(const task&) -> task& = delete;

  /** @brief Awaiter that transfers one child frame into its parent task. */
  class awaiter {
    handle_type _handle;

  public:
    /**
     * @brief Construct an awaiter owning a child coroutine frame.
     * @param handle Child frame whose ownership transfers.
     */
    explicit awaiter(handle_type handle) noexcept;

    /** @brief Destroy the completed child coroutine frame. */
    ~awaiter();

    /** @brief Awaiters cannot be copied. */
    awaiter(const awaiter&) = delete;

    /** @brief Awaiters cannot be copy-assigned. */
    auto operator=(const awaiter&) -> awaiter& = delete;

    /**
     * @brief Move ownership of a child coroutine frame.
     * @param other Awaiter whose frame transfers.
     */
    awaiter(awaiter&& other) noexcept;

    /**
     * @brief Report that lazy child tasks always suspend their parent.
     * @return Always `false`.
     */
    [[nodiscard]] constexpr auto await_ready() const noexcept -> bool {
      return false;
    }

    /**
     * @brief Inherit execution context and defer the child through the executor.
     * @tparam ParentPromise Parent promise exposing executor and cancellation context.
     * @param continuation Suspended parent coroutine.
     */
    template <typename ParentPromise> auto await_suspend(std::coroutine_handle<ParentPromise> continuation) -> void {
      auto& parent          = continuation.promise();
      auto& promise         = _handle.promise();
      promise._executor     = std::addressof(parent.current_executor());
      promise._stop_token   = parent.stop_token();
      promise._continuation = continuation;
      const auto child      = _handle;
      promise._executor->post([child] { child.resume(); });
    }

    /** @brief Complete the child await or rethrow its captured exception. */
    auto await_resume() -> void;
  };

  /**
   * @brief Transfer this task into an awaiter.
   * @return Awaiter owning the child coroutine frame.
   */
  auto operator co_await() && noexcept -> awaiter;

  /** @brief Promise implementation for a void task. */
  class promise_type {
    executor*                               _executor{};
    std::stop_token                         _stop_token;
    std::coroutine_handle<>                 _continuation{};
    std::function<void(std::exception_ptr)> _completion;
    std::exception_ptr                      _exception;

    friend class task;

  public:
    /**
     * @brief Create the lazy task returned to the caller.
     * @return Task owning this promise's coroutine frame.
     */
    auto get_return_object() noexcept -> task;

    /**
     * @brief Keep a newly created task lazy.
     * @return Initial suspension marker.
     */
    constexpr auto initial_suspend() const noexcept -> std::suspend_always {
      return {};
    }

    /** @brief Final awaiter that defers parent or scope notification. */
    class final_awaiter {
    public:
      /**
       * @brief Report that terminal notification requires suspension.
       * @return Always `false`.
       */
      [[nodiscard]] constexpr auto await_ready() const noexcept -> bool {
        return false;
      }

      /**
       * @brief Defer the parent continuation or owning-scope completion.
       * @param handle Completed task coroutine.
       */
      auto await_suspend(handle_type handle) const noexcept -> void;

      /** @brief Leave the completed coroutine suspended for its owner to destroy. */
      constexpr auto await_resume() const noexcept -> void {
      }
    };

    /**
     * @brief Suspend at completion and notify the structured owner later.
     * @return Terminal notification awaiter.
     */
    constexpr auto final_suspend() const noexcept -> final_awaiter {
      return {};
    }

    /** @brief Complete a void task successfully. */
    constexpr auto return_void() const noexcept -> void {
    }

    /** @brief Capture an exception so an awaiting task or scope observes it. */
    auto unhandled_exception() noexcept -> void;

    /**
     * @brief Return the executor currently owning this task.
     * @return Executor inherited from the parent or scope.
     */
    auto current_executor() const noexcept -> executor&;

    /**
     * @brief Return the cancellation token inherited from the structured scope.
     * @return Current task cancellation token.
     */
    auto stop_token() const noexcept -> std::stop_token;
  };
};

/** @brief Observed terminal state of all children joined so far. */
export struct scope_result {
  std::size_t                     completed_; /**< Number of child tasks completed. */
  std::vector<std::exception_ptr> failures_;  /**< Exceptions observed from child tasks. */
};

/** @brief Structured owner that cancels and joins every spawned child task. */
export class task_scope {
  executor*                       _executor;
  std::stop_source                _stop_source;
  mutable std::mutex              _mutex;
  std::condition_variable         _completed;
  std::size_t                     _children{};
  std::size_t                     _completed_count{};
  std::vector<std::exception_ptr> _failures;
  std::function<void()>           _on_child_completed;

  auto child_completed(std::exception_ptr failure) -> void;
  auto drain() noexcept -> void;

public:
  /**
   * @brief Construct a structured scope on one executor.
   * @param target Executor that owns every spawned child and continuation.
   */
  explicit task_scope(executor& target) noexcept;

  /**
   * @brief Construct a structured scope that reports each child's completion.
   *
   * A scheduler uses this to wake when a slot frees, without polling `active()`.
   * @param target Executor that owns every spawned child and continuation.
   * @param on_child_completed Called after each child completes and is counted, on the thread that completed
   *        it, with no scope lock held. It must not throw.
   */
  task_scope(executor& target, std::function<void()> on_child_completed) noexcept;

  /** @brief Request cancellation and join every remaining child. */
  ~task_scope();

  /** @brief Task scopes cannot be copied. */
  task_scope(const task_scope&) = delete;

  /** @brief Task scopes cannot be copy-assigned. */
  auto operator=(const task_scope&) -> task_scope& = delete;

  /**
   * @brief Spawn one owned child unless cancellation has already begun.
   * @param child Lazy void task whose ownership transfers to this scope.
   * @return `true` when the child was accepted.
   */
  auto spawn(task<void> child) -> bool;

  /**
   * @brief Request cooperative cancellation for this scope and its children.
   * @return `true` only for the first cancellation request.
   */
  auto request_stop() noexcept -> bool;

  /**
   * @brief Return the token inherited by current and future child tasks.
   * @return Scope cancellation token.
   */
  [[nodiscard]] auto stop_token() const noexcept -> std::stop_token;

  /**
   * @brief Drive or wait for all owned child tasks and observe their failures.
   * @return Snapshot of completed children and captured exceptions.
   */
  auto join() -> scope_result;

  /**
   * @brief Observe completed children and failures without waiting for active work.
   * @return Current completion and captured-exception snapshot.
   */
  [[nodiscard]] auto snapshot() const -> scope_result;

  /**
   * @brief Return the number of children that have not completed.
   * @return Snapshot of active child count.
   */
  [[nodiscard]] auto active() const -> std::size_t;
};

} // namespace centurion::engine::async
