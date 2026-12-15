/**
 * @file
 * @brief Implements in-process run-change notification subscriptions.
 *
 * Registrations attach callbacks to run identities and detach through RAII, allowing workflow writers to wake local
 * watchers without making notifications part of durable state.
 * @see centurion.engine.notify
 * @see centurion.engine.workflow
 */
module centurion.engine.notify;

import std;

namespace centurion::engine::notify {
namespace {

// Thread-local pointer to the callback_guard whose callback is currently
// executing on this thread.  Used in remove_global() and remove_run() to
// detect self-unsubscribe: if the thread calling the registration destructor
// is the same thread currently executing the callback for that subscription,
// waiting on the guard would self-deadlock.  The destructor skips the wait in
// that case; the subscriber is responsible for keeping any by-reference
// captures alive until the callback returns normally.
thread_local callback_guard* tl_active_guard = nullptr;

} // namespace

registration::~registration() {
  if (!_notifier) {
    return;
  }
  if (_is_run_subscription) {
    _notifier->remove_run(_run_id, _id);
  } else {
    _notifier->remove_global(_id);
  }
}

registration::registration(registration&& other) noexcept
    : _notifier(std::exchange(other._notifier, nullptr)), _id(other._id), _is_run_subscription(other._is_run_subscription),
      _run_id(std::move(other._run_id)) {
}

auto registration::operator=(registration&& other) noexcept -> registration& {
  if (this != std::addressof(other)) {
    if (_notifier) {
      if (_is_run_subscription) {
        _notifier->remove_run(_run_id, _id);
      } else {
        _notifier->remove_global(_id);
      }
    }
    _notifier            = std::exchange(other._notifier, nullptr);
    _id                  = other._id;
    _is_run_subscription = other._is_run_subscription;
    _run_id              = std::move(other._run_id);
  }
  return *this;
}

auto run_notifier::remove_global(subscription_id id) noexcept -> void {
  std::shared_ptr<callback_guard> guard;
  {
    std::scoped_lock lock(_mutex);
    auto             it = std::ranges::find(_global, id, &subscription::id_);
    if (it != _global.end()) {
      guard = it->guard_;
      _global.erase(it);
    }
  }
  // Block until any in-flight invocation of this callback completes.  The
  // notifier mutex is NOT held during this wait, preserving the no-deadlock
  // property.  Skip the wait when the current thread is itself executing the
  // callback (self-unsubscribe) to avoid self-deadlock.
  if (guard && guard.get() != tl_active_guard) {
    std::unique_lock lock(guard->mutex_);
    guard->cv_.wait(lock, [&] { return guard->count_ == 0; });
  }
}

auto run_notifier::remove_run(const std::string& run_id, subscription_id id) noexcept -> void {
  std::shared_ptr<callback_guard> guard;
  {
    std::scoped_lock lock(_mutex);
    auto             entry = _per_run.find(run_id);
    if (entry != _per_run.end()) {
      auto& vec = entry->second;
      auto  it  = std::ranges::find(vec, id, &subscription::id_);
      if (it != vec.end()) {
        guard = it->guard_;
        vec.erase(it);
      }
      if (vec.empty()) {
        _per_run.erase(entry);
        // Prune the HWM entry for this run when no per-run subscribers remain
        // and no wait() calls are currently active for it.
        if (_waiters.find(run_id) == _waiters.end()) {
          _hwm.erase(run_id);
        }
      }
    }
  }
  if (guard && guard.get() != tl_active_guard) {
    std::unique_lock lock(guard->mutex_);
    guard->cv_.wait(lock, [&] { return guard->count_ == 0; });
  }
}

auto run_notifier::publish_key(std::string_view run_id, std::uint64_t sequence) -> void {
  struct pending_invoke {
    hint_callback                   callback_;
    std::shared_ptr<callback_guard> guard_;
  };
  std::vector<pending_invoke> to_invoke;
  {
    std::scoped_lock lock(_mutex);
    if (_quiesced) {
      return;
    }
    const auto run_key = std::string(run_id);

    // Track the high-water mark for this run only when there is genuine
    // interest in it.  Specifically:
    //   (a) There is a per-run subscriber or active wait() for this exact
    //       run, which requires the HWM to coalesce and wake it; OR
    //   (b) There are NO subscribers registered at all (no global, no
    //       per-run for any run).  In that case nobody received the hint as
    //       a callback, so the HWM is the only delivery channel available
    //       for a subsequent wait() call.
    // When at least one global subscriber is registered but there is no
    // per-run interest for this run, the hint is delivered exclusively via
    // the global callback and storing a HWM entry would accumulate unbounded
    // state in a long-running daemon as completed runs are never revisited.
    bool       should_notify         = false;
    const bool has_per_run_interest  = _waiters.count(run_key) > 0 || _per_run.count(run_key) > 0;
    const bool no_subscribers_at_all = _global.empty() && _per_run.empty();
    if (has_per_run_interest || no_subscribers_at_all) {
      auto& current = _hwm[run_key];
      if (sequence > current) {
        current       = sequence;
        should_notify = true;
      }
    }

    // Collect global subscribers — always fire regardless of HWM.
    // Increment in-flight count while holding the notifier mutex so that
    // remove_global() cannot observe count == 0 between here and the
    // actual invocation.
    for (const auto& sub : _global) {
      {
        std::lock_guard g(sub.guard_->mutex_);
        sub.guard_->count_++;
      }
      to_invoke.push_back({sub.callback_, sub.guard_});
    }
    // Collect per-run subscribers.
    if (const auto it = _per_run.find(run_key); it != _per_run.end()) {
      for (const auto& sub : it->second) {
        {
          std::lock_guard g(sub.guard_->mutex_);
          sub.guard_->count_++;
        }
        to_invoke.push_back({sub.callback_, sub.guard_});
      }
    }
    // Notify CV waiters only when the HWM actually advanced.
    if (should_notify) {
      _condition.notify_all();
    }
  }
  // Fire callbacks outside the lock — they must be non-blocking.
  // RAII guards ensure tl_active_guard is restored and count_ is
  // decremented even if a callback throws.
  //
  // Exception containment (see publish() Doxygen): each invocation is
  // wrapped in try/catch(...) that discards the exception.  Without this,
  // an exception from item N's callback would unwind straight out of this
  // loop, skipping the count_scope construction — and therefore the
  // in-flight decrement — for every item after N in to_invoke.  Those later
  // subscriptions would be permanently stranded with count_ > 0, wedging
  // their registration destructor (remove_global()/remove_run()) and any
  // wait() caller forever.  Catching per-invocation instead guarantees every
  // to_invoke entry runs its count_scope exactly once, keeps delivering
  // hints to the remaining subscribers regardless of an earlier failure, and
  // ensures publish() itself never throws into its caller (notably the
  // store's post-commit hook, which invokes it with no exception handling of
  // its own).
  for (auto& item : to_invoke) {
    // Restore the thread-local active guard on scope exit so that
    // self-unsubscribe detection in remove_global() / remove_run() is
    // correct even if the callback throws.
    struct tl_scope {
      callback_guard*& ref_;
      callback_guard*  saved_;
      ~tl_scope() noexcept {
        ref_ = saved_;
      }
    } tl_guard{tl_active_guard, tl_active_guard};
    tl_active_guard = item.guard_.get();

    // Decrement in-flight count and wake any waiting destructor on scope
    // exit, guaranteeing cleanup whether the callback returns normally or
    // throws (contained below).
    struct count_scope {
      std::shared_ptr<callback_guard> guard_;
      ~count_scope() noexcept {
        {
          std::lock_guard g(guard_->mutex_);
          guard_->count_--;
        }
        guard_->cv_.notify_all();
      }
    } count_guard{item.guard_};

    try {
      item.callback_(run_id, sequence);
    } catch (...) {
      // Contained and discarded — see publish()'s "Exception containment"
      // contract in notify.cppm.  Delivery continues to the next entry in
      // to_invoke.
    }
  }
}

auto run_notifier::publish(std::string_view run_id, std::uint64_t sequence) -> void {
  publish_key(run_id, sequence);
}

auto run_notifier::subscribe(hint_callback callback) -> registration {
  std::scoped_lock lock(_mutex);
  const auto       id    = _next_id++;
  auto             guard = std::make_shared<callback_guard>();
  _global.push_back(subscription{.id_ = id, .callback_ = std::move(callback), .guard_ = guard});
  return registration(*this, id, false, {});
}

auto run_notifier::subscribe_key(std::string_view run_id, hint_callback callback) -> registration {
  const auto       key = std::string(run_id);
  std::scoped_lock lock(_mutex);
  const auto       id    = _next_id++;
  auto             guard = std::make_shared<callback_guard>();
  _per_run[key].push_back(subscription{.id_ = id, .callback_ = std::move(callback), .guard_ = guard});
  return registration(*this, id, true, key);
}

auto run_notifier::subscribe_run(std::string_view run_id, hint_callback callback) -> registration {
  return subscribe_key(run_id, std::move(callback));
}

auto run_notifier::wait_key(std::string_view run_id, std::uint64_t after_sequence, std::stop_token token)
    -> std::optional<std::uint64_t> {
  const auto                   run_key = std::string(run_id);
  std::unique_lock<std::mutex> lock(_mutex);
  if (_quiesced) {
    return std::nullopt;
  }
  // Early return: the HWM already satisfies the caller without blocking.
  if (const auto it = _hwm.find(run_key); it != _hwm.end() && it->second > after_sequence) {
    const auto result = it->second;
    // Prune the HWM entry immediately when nobody else is interested.
    if (_waiters.find(run_key) == _waiters.end() && _per_run.find(run_key) == _per_run.end()) {
      _hwm.erase(run_key);
    }
    return result;
  }
  // Blocking path: register this call as an active waiter so that
  // remove_run() does not prune the HWM entry while we are blocked.
  _waiters[run_key]++;
  // RAII guard: decrement the waiter count and prune the HWM entry on scope
  // exit even if _condition.wait() propagates an exception.  The guard
  // captures references to members by pointer so that it is safe to
  // declare it while the lock is held and to execute it on stack unwind.
  struct waiter_scope {
    std::unordered_map<std::string, int>&                       waiters_;
    std::unordered_map<std::string, std::uint64_t>&             hwm_;
    std::unordered_map<std::string, std::vector<subscription>>& per_run_;
    const std::string&                                          key_;
    ~waiter_scope() noexcept {
      if (--waiters_[key_] == 0) {
        waiters_.erase(key_);
        if (per_run_.find(key_) == per_run_.end()) {
          hwm_.erase(key_);
        }
      }
    }
  } waiter_guard{_waiters, _hwm, _per_run, run_key};

  const auto satisfied = _condition.wait(lock, token, [&]() -> bool {
    if (_quiesced) {
      return true;
    }
    const auto it = _hwm.find(run_key);
    return it != _hwm.end() && it->second > after_sequence;
  });
  // Capture the result value while the lock is held and BEFORE returning:
  // waiter_guard destructs on scope exit (during the return), decrementing
  // _waiters and pruning _hwm, so the HWM must be read first.
  std::optional<std::uint64_t> result;
  if (satisfied && !_quiesced && !token.stop_requested()) {
    if (const auto it = _hwm.find(run_key); it != _hwm.end() && it->second > after_sequence) {
      result = it->second;
    }
  }
  return result;
}

auto run_notifier::wait(std::string_view run_id, std::uint64_t after_sequence, std::stop_token token)
    -> std::optional<std::uint64_t> {
  return wait_key(run_id, after_sequence, token);
}

auto run_notifier::wait_key_for(std::string_view run_id, std::uint64_t after_sequence, std::stop_token token,
                                std::chrono::milliseconds timeout) -> std::optional<std::uint64_t> {
  if (timeout <= std::chrono::milliseconds::zero()) {
    return std::nullopt;
  }
  const auto       key = std::string(run_id);
  std::unique_lock lock(_mutex);
  if (_quiesced || token.stop_requested()) {
    return std::nullopt;
  }
  ++_waiters[key];
  struct waiter_scope {
    run_notifier* notifier_;
    std::string   key_;
    ~waiter_scope() {
      auto entry = notifier_->_waiters.find(key_);
      if (entry != notifier_->_waiters.end() && --entry->second == 0) {
        notifier_->_waiters.erase(entry);
        if (notifier_->_per_run.find(key_) == notifier_->_per_run.end()) {
          notifier_->_hwm.erase(key_);
        }
      }
    }
  } waiter{this, key};
  _condition.wait_for(lock, token, timeout, [&] {
    const auto current = _hwm.find(key);
    return _quiesced || (current != _hwm.end() && current->second > after_sequence);
  });
  const auto current = _hwm.find(key);
  if (_quiesced || token.stop_requested() || current == _hwm.end() || current->second <= after_sequence) {
    return std::nullopt;
  }
  return current->second;
}

auto run_notifier::quiesce() -> void {
  {
    std::scoped_lock lock(_mutex);
    _quiesced = true;
    _hwm.clear();
  }
  _condition.notify_all();
}

auto run_notifier::tracked_runs() const noexcept -> std::size_t {
  std::scoped_lock lock(_mutex);
  return _hwm.size();
}

} // namespace centurion::engine::notify
