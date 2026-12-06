/**
 * @file
 * @brief Implements the engine's executor, timer, task, and stream primitives.
 *
 * The implementation schedules structured C++ coroutines on standard-library threads, preserving executor affinity,
 * cancellation, and bounded ownership for the engine's asynchronous subsystems.
 * @see centurion.engine.async
 */
module centurion.engine.async;

import std;

namespace centurion::engine::async {

auto executor::post(work_item work) -> void {
  if (try_post(std::move(work)) != schedule_status::accepted) {
    std::terminate();
  }
}

auto executor::post_at(std::chrono::steady_clock::time_point deadline, work_item work) -> timer_registration {
  auto registration = try_post_at(deadline, std::move(work));
  if (!registration) {
    std::terminate();
  }
  return std::move(*registration);
}

timer_registration::timer_registration() : _cancelled(std::make_shared<std::atomic_bool>(false)) {
}

auto timer_registration::cancel() noexcept -> bool {
  auto expected = false;
  return _cancelled->compare_exchange_strong(expected, true, std::memory_order_acq_rel);
}

auto timer_registration::cancelled() const noexcept -> bool {
  return _cancelled->load(std::memory_order_acquire);
}

auto manual_executor::try_post(work_item work) -> schedule_status {
  std::scoped_lock lock(_mutex);
  _work.push_back(std::move(work));
  return schedule_status::accepted;
}

auto manual_executor::try_post_at(std::chrono::steady_clock::time_point deadline, work_item work)
    -> std::expected<timer_registration, schedule_status> {
  timer_registration registration;
  std::scoped_lock   lock(_mutex);
  _timers.push_back(timed_work{
      .deadline_     = deadline,
      .sequence_     = _next_sequence++,
      .registration_ = registration,
      .work_         = std::move(work),
  });
  return registration;
}

auto manual_executor::now() const -> std::chrono::steady_clock::time_point {
  std::scoped_lock lock(_mutex);
  return _now;
}

auto manual_executor::run_one() -> bool {
  work_item work;
  {
    std::scoped_lock lock(_mutex);
    std::erase_if(_timers, [](const timed_work& timer) { return timer.registration_.cancelled(); });
    if (!_work.empty()) {
      work = std::move(_work.front());
      _work.pop_front();
    } else {
      const auto earliest = std::ranges::min_element(_timers, [](const timed_work& left, const timed_work& right) {
        return std::tie(left.deadline_, left.sequence_) < std::tie(right.deadline_, right.sequence_);
      });
      if (earliest == _timers.end() || earliest->deadline_ > _now) {
        return false;
      }
      work = std::move(earliest->work_);
      _timers.erase(earliest);
    }
  }
  work();
  return true;
}

auto manual_executor::run_until_idle() -> std::size_t {
  std::size_t count = 0;
  while (run_one()) {
    ++count;
  }
  return count;
}

auto manual_executor::advance_to(std::chrono::steady_clock::time_point target) -> std::size_t {
  {
    std::scoped_lock lock(_mutex);
    if (target < _now) {
      throw std::invalid_argument("manual executor time cannot move backwards");
    }
  }
  auto count = run_until_idle();
  while (true) {
    std::optional<std::chrono::steady_clock::time_point> next_deadline;
    {
      std::scoped_lock lock(_mutex);
      std::erase_if(_timers, [](const timed_work& timer) { return timer.registration_.cancelled(); });
      const auto earliest = std::ranges::min_element(_timers, [](const timed_work& left, const timed_work& right) {
        return std::tie(left.deadline_, left.sequence_) < std::tie(right.deadline_, right.sequence_);
      });
      if (earliest == _timers.end() || earliest->deadline_ > target) {
        _now = target;
        break;
      }
      _now          = std::max(_now, earliest->deadline_);
      next_deadline = _now;
    }
    if (next_deadline) {
      count += run_until_idle();
    }
  }
  return count;
}

auto manual_executor::advance_by(std::chrono::steady_clock::duration duration) -> std::size_t {
  if (duration < std::chrono::steady_clock::duration::zero()) {
    throw std::invalid_argument("manual executor time cannot move backwards");
  }
  return advance_to(now() + duration);
}

auto manual_executor::pending() const -> std::size_t {
  std::scoped_lock lock(_mutex);
  return _work.size() + static_cast<std::size_t>(std::ranges::count_if(
                            _timers, [](const timed_work& timer) { return !timer.registration_.cancelled(); }));
}

thread_executor::thread_executor() : _thread([this](std::stop_token token) { run(token); }) {
}

thread_executor::~thread_executor() {
  {
    std::scoped_lock lock(_mutex);
    _stopping = true;
  }
  _thread.request_stop();
  _ready.notify_all();
}

auto thread_executor::try_post(work_item work) -> schedule_status {
  {
    std::scoped_lock lock(_mutex);
    if (_stopping) {
      return schedule_status::stopped;
    }
    _work.push_back(std::move(work));
  }
  _ready.notify_one();
  return schedule_status::accepted;
}

auto thread_executor::try_post_at(std::chrono::steady_clock::time_point deadline, work_item work)
    -> std::expected<timer_registration, schedule_status> {
  timer_registration registration;
  {
    std::scoped_lock lock(_mutex);
    if (_stopping) {
      return std::unexpected(schedule_status::stopped);
    }
    _timers.push_back(timed_work{
        .deadline_     = deadline,
        .sequence_     = _next_sequence++,
        .registration_ = registration,
        .work_         = std::move(work),
    });
  }
  _ready.notify_one();
  return registration;
}

auto thread_executor::now() const -> std::chrono::steady_clock::time_point {
  return std::chrono::steady_clock::now();
}

auto thread_executor::run_one() -> bool {
  return false;
}

auto thread_executor::pending() const -> std::size_t {
  std::scoped_lock lock(_mutex);
  return _work.size() + static_cast<std::size_t>(std::ranges::count_if(
                            _timers, [](const timed_work& timer) { return !timer.registration_.cancelled(); }));
}

auto thread_executor::run(std::stop_token token) -> void {
  while (true) {
    work_item work;
    {
      std::unique_lock lock(_mutex);
      while (true) {
        std::erase_if(_timers, [](const timed_work& timer) { return timer.registration_.cancelled(); });
        if (!_work.empty()) {
          work = std::move(_work.front());
          _work.pop_front();
          break;
        }
        const auto earliest = std::ranges::min_element(_timers, [](const timed_work& left, const timed_work& right) {
          return std::tie(left.deadline_, left.sequence_) < std::tie(right.deadline_, right.sequence_);
        });
        if (earliest != _timers.end() && earliest->deadline_ <= std::chrono::steady_clock::now()) {
          work = std::move(earliest->work_);
          _timers.erase(earliest);
          break;
        }
        if (_stopping || token.stop_requested()) {
          _timers.clear();
          return;
        }
        if (earliest == _timers.end()) {
          _ready.wait(lock);
        } else {
          _ready.wait_until(lock, earliest->deadline_);
        }
      }
    }
    work();
  }
}

blocking_executor::blocking_executor(blocking_executor_config configuration) : _queue_capacity(configuration.queue_capacity_) {
  if (configuration.worker_count_ == 0U || configuration.queue_capacity_ == 0U) {
    throw std::invalid_argument("blocking executor limits must be non-zero");
  }
  _workers.reserve(configuration.worker_count_);
  for (std::size_t index = 0; index < configuration.worker_count_; ++index) {
    _workers.emplace_back([this](std::stop_token token) { run(token); });
  }
}

blocking_executor::~blocking_executor() {
  {
    std::scoped_lock lock(_mutex);
    _stopping = true;
  }
  _ready.notify_all();
}

auto blocking_executor::try_post(work_item work) -> schedule_status {
  {
    std::scoped_lock lock(_mutex);
    if (_stopping) {
      return schedule_status::stopped;
    }
    if (_work.size() >= _queue_capacity) {
      return schedule_status::saturated;
    }
    _work.push_back(std::move(work));
  }
  _ready.notify_one();
  return schedule_status::accepted;
}

auto blocking_executor::try_post_at(std::chrono::steady_clock::time_point, work_item)
    -> std::expected<timer_registration, schedule_status> {
  return std::unexpected(schedule_status::stopped);
}

auto blocking_executor::now() const -> std::chrono::steady_clock::time_point {
  return std::chrono::steady_clock::now();
}

auto blocking_executor::run_one() -> bool {
  return false;
}

auto blocking_executor::pending() const -> std::size_t {
  std::scoped_lock lock(_mutex);
  return _work.size();
}

auto blocking_executor::run(std::stop_token token) -> void {
  while (true) {
    work_item work;
    {
      std::unique_lock lock(_mutex);
      _ready.wait(lock, [this, token] { return !_work.empty() || _stopping || token.stop_requested(); });
      if (_work.empty()) {
        if (_stopping || token.stop_requested()) {
          return;
        }
        continue;
      }
      work = std::move(_work.front());
      _work.pop_front();
    }
    work();
  }
}

auto sleep_awaitable::state::post_resume() -> void {
  if (resume_posted_.exchange(true, std::memory_order_acq_rel)) {
    return;
  }
  const auto continuation = continuation_;
  executor_->post([continuation] { continuation.resume(); });
}

auto sleep_awaitable::state::finish(bool cancelled) -> void {
  if (completed_.exchange(true, std::memory_order_acq_rel)) {
    return;
  }
  cancelled_.store(cancelled, std::memory_order_release);
  timer_.cancel();
  if (armed_.load(std::memory_order_acquire)) {
    post_resume();
  }
}

auto sleep_awaitable::state::arm() -> void {
  armed_.store(true, std::memory_order_release);
  if (completed_.load(std::memory_order_acquire)) {
    post_resume();
  }
}

sleep_awaitable::sleep_awaitable(std::chrono::steady_clock::duration delay) : _state(std::make_shared<state>()), _delay(delay) {
  if (delay < std::chrono::steady_clock::duration::zero()) {
    throw std::invalid_argument("timer delay cannot be negative");
  }
}

sleep_awaitable::sleep_awaitable(std::chrono::steady_clock::duration delay, std::stop_token token) : sleep_awaitable(delay) {
  _stop_token = token;
}

sleep_awaitable::sleep_awaitable(std::chrono::steady_clock::time_point deadline)
    : _state(std::make_shared<state>()), _deadline(deadline) {
}

sleep_awaitable::sleep_awaitable(std::chrono::steady_clock::time_point deadline, std::stop_token token)
    : sleep_awaitable(deadline) {
  _stop_token = token;
}

auto sleep_awaitable::await_resume() -> wait_status {
  _state->cancellation_.reset();
  _state->timer_.cancel();
  return _state->cancelled_.load(std::memory_order_acquire) ? wait_status::cancelled : wait_status::elapsed;
}

auto sleep_until(std::chrono::steady_clock::time_point deadline) -> sleep_awaitable {
  return sleep_awaitable(deadline);
}

auto sleep_until(std::chrono::steady_clock::time_point deadline, std::stop_token token) -> sleep_awaitable {
  return sleep_awaitable(deadline, token);
}

auto task<void>::start(executor& target, std::stop_token token, std::function<void(std::exception_ptr)> completion) -> bool {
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

task<void>::~task() {
  if (_handle) {
    _handle.destroy();
  }
}

task<void>::task(task&& other) noexcept : _handle(std::exchange(other._handle, handle_type{})) {
}

auto task<void>::operator=(task&& other) noexcept -> task& {
  if (this != std::addressof(other)) {
    if (_handle) {
      _handle.destroy();
    }
    _handle = std::exchange(other._handle, handle_type{});
  }
  return *this;
}

task<void>::awaiter::awaiter(handle_type handle) noexcept : _handle(handle) {
}

task<void>::awaiter::~awaiter() {
  if (_handle) {
    _handle.destroy();
  }
}

task<void>::awaiter::awaiter(awaiter&& other) noexcept : _handle(std::exchange(other._handle, handle_type{})) {
}

auto task<void>::awaiter::await_resume() -> void {
  if (_handle.promise()._exception) {
    std::rethrow_exception(_handle.promise()._exception);
  }
}

auto task<void>::operator co_await() && noexcept -> awaiter {
  return awaiter(std::exchange(_handle, handle_type{}));
}

auto task<void>::promise_type::get_return_object() noexcept -> task {
  return task(handle_type::from_promise(*this));
}

auto task<void>::promise_type::final_awaiter::await_suspend(handle_type handle) const noexcept -> void {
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

auto task<void>::promise_type::unhandled_exception() noexcept -> void {
  _exception = std::current_exception();
}

auto task<void>::promise_type::current_executor() const noexcept -> executor& {
  return *_executor;
}

auto task<void>::promise_type::stop_token() const noexcept -> std::stop_token {
  return _stop_token;
}

task_scope::task_scope(executor& target) noexcept : _executor(std::addressof(target)) {
}

task_scope::task_scope(executor& target, std::function<void()> on_child_completed) noexcept
    : _executor(std::addressof(target)), _on_child_completed(std::move(on_child_completed)) {
}

task_scope::~task_scope() {
  request_stop();
  drain();
}

auto task_scope::child_completed(std::exception_ptr failure) -> void {
  // Copied under the lock: once the count drops, a joiner may destroy this scope. The joiner is woken under the lock
  // too: a joiner that wakes on its own and sees the count at zero may destroy the scope as soon as the lock is
  // released, so nothing of it, not even its condition variable, may be touched after that.
  std::function<void()> observer;
  {
    std::scoped_lock lock(_mutex);
    observer = _on_child_completed;
    if (failure) {
      _failures.push_back(std::move(failure));
    }
    ++_completed_count;
    --_children;
    _completed.notify_all();
  }
  if (observer) {
    observer();
  }
}

auto task_scope::drain() noexcept -> void {
  while (true) {
    {
      std::scoped_lock lock(_mutex);
      if (_children == 0) {
        return;
      }
    }
    if (!_executor->run_one()) {
      std::unique_lock lock(_mutex);
      _completed.wait(lock, [this] { return _children == 0; });
    }
  }
}

auto task_scope::spawn(task<void> child) -> bool {
  {
    std::scoped_lock lock(_mutex);
    if (_stop_source.stop_requested()) {
      return false;
    }
    ++_children;
  }
  if (!child.start(*_executor, _stop_source.get_token(),
                   [this](std::exception_ptr failure) { child_completed(std::move(failure)); })) {
    std::scoped_lock lock(_mutex);
    --_children;
    _completed.notify_all();
    return false;
  }
  return true;
}

auto task_scope::request_stop() noexcept -> bool {
  return _stop_source.request_stop();
}

auto task_scope::stop_token() const noexcept -> std::stop_token {
  return _stop_source.get_token();
}

auto task_scope::join() -> scope_result {
  drain();
  return snapshot();
}

auto task_scope::snapshot() const -> scope_result {
  std::scoped_lock lock(_mutex);
  return scope_result{.completed_ = _completed_count, .failures_ = _failures};
}

auto task_scope::active() const -> std::size_t {
  std::scoped_lock lock(_mutex);
  return _children;
}

} // namespace centurion::engine::async
