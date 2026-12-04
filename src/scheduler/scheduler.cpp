/// @file
/// @brief Implements the pass, run-control reconciliation and the continuous loop.
module centurion.engine.scheduler;

import std;

namespace centurion::engine::scheduler {

namespace {

// Interaction expiry and recovery work through bounded prefixes; the store caps them at 100.
constexpr std::size_t interaction_batch = 100;

auto store_error(std::string_view step, std::string_view message) -> error {
  return error(error_code::store, std::format("{}: {}", step, message));
}

} // namespace

auto pass_report::idle() const noexcept -> bool {
  return evaluations_started_ == 0U && activities_started_ == 0U && evaluations_in_flight_ == 0U && activities_in_flight_ == 0U;
}

auto reconcile_run_controls(store::run_control_repository& controls, workflow::workflow_worker& workflows,
                            activity::activity_worker& activities, const std::function<std::string()>& identifiers,
                            const std::function<store::timestamp()>& now) -> std::expected<void, std::string> {
  auto controlled = controls.controlled_runs();
  if (!controlled) {
    return std::unexpected(std::string(controlled.error().message()));
  }
  std::set<std::string>           pause_roots;
  std::unordered_set<std::string> evaluator_drained;
  for (auto const& entry : *controlled) {
    workflows.request_stop(entry.run_.id_);
    if (workflows.evaluator_drained(entry.run_.id_)) {
      evaluator_drained.insert(entry.run_.id_);
    }
    if (entry.run_.control_intent_ == store::run_control_intent::cancel) {
      activities.request_stop_run(entry.run_.id_);
    } else if (entry.run_.control_origin_run_id_) {
      pause_roots.insert(*entry.run_.control_origin_run_id_);
    }
  }
  for (auto const& root : pause_roots) {
    auto quiesced = controls.quiesce(store::run_quiescence_request{
        .run_id_                    = root,
        .correlation_id_            = root,
        .quiesced_at_               = now(),
        .evaluator_drained_run_ids_ = evaluator_drained,
        .event_factory_ = [&identifiers, root](std::string_view, std::string_view event_type, std::optional<std::string_view>,
                                               std::uint64_t control_generation,
                                               std::uint64_t) -> std::expected<store::run_control_event_values, store::error> {
          return store::run_control_event_values{
              .id_           = identifiers(),
              .payload_json_ = std::format(
                  R"json({{"schema_version":1,"control_generation":{},"control_origin_run_id":"{}","event_type":"{}"}})json",
                  control_generation, root, event_type)};
        }});
    if (!quiesced) {
      return std::unexpected(std::string(quiesced.error().message()));
    }
  }
  return {};
}

// ---------------------------------------------------------------------------
// wake

/// @cond internal
// The loop arms a fresh stop source before each pass and sleeps on its token. A wake (a commit, a
// finished child, cancellation) requests stop on whichever source is armed, so one that arrives during
// the pass ends the following sleep at once and is never lost.
struct scheduler::wake_state {
  std::mutex                        mutex;
  std::shared_ptr<std::stop_source> armed{std::make_shared<std::stop_source>()};

  auto arm() -> std::stop_token {
    std::scoped_lock lock(mutex);
    armed = std::make_shared<std::stop_source>();
    return armed->get_token();
  }

  auto wake() -> void {
    std::shared_ptr<std::stop_source> current;
    {
      std::scoped_lock lock(mutex);
      current = armed;
    }
    current->request_stop();
  }
};
/// @endcond

// ---------------------------------------------------------------------------
// scheduler

scheduler::scheduler(parts borrowed, async::executor& executor)
    : _parts(std::move(borrowed)), _wake(std::make_shared<wake_state>()),
      _children(std::make_unique<async::task_scope>(executor, [wake = _wake] { wake->wake(); })),
      _passes(std::make_unique<std::atomic<std::uint64_t>>(0)) {
}

scheduler::scheduler(scheduler&& other) noexcept                    = default;
auto scheduler::operator=(scheduler&& other) noexcept -> scheduler& = default;
scheduler::~scheduler()                                             = default;

auto scheduler::create(parts borrowed, async::executor& executor) -> std::expected<scheduler, error> {
  if (borrowed.workflows_ == nullptr || borrowed.activities_ == nullptr || borrowed.controls_ == nullptr ||
      borrowed.interactions_ == nullptr || borrowed.workflow_worker_ == nullptr || borrowed.activity_worker_ == nullptr ||
      !borrowed.clock_ || !borrowed.identifiers_) {
    return std::unexpected(error(error_code::invalid_configuration,
                                 "a scheduler needs every repository, both workers, a clock and an identifier source"));
  }
  return scheduler(std::move(borrowed), executor);
}

auto scheduler::pass(limits const& bounds) -> std::expected<pass_report, error> {
  auto&       p = _parts;
  pass_report report;
  // Counted before anything is read, so a pass numbered above a value read after a commit sees it.
  report.ordinal_ = _passes->fetch_add(1, std::memory_order_seq_cst) + 1;
  auto const now  = p.clock_();

  // 1. Run controls first, so nothing paused or cancelled is admitted or dispatched below.
  if (auto reconciled = reconcile_run_controls(*p.controls_, *p.workflow_worker_, *p.activity_worker_, p.identifiers_, p.clock_);
      !reconciled) {
    return std::unexpected(store_error("reconcile run controls", reconciled.error()));
  }
  if (auto checked = p.interactions_->pending_for_recovery(interaction_batch); !checked) {
    return std::unexpected(store_error("check pending interactions", checked.error().message()));
  }
  auto expired = p.interactions_->expire_due(now, interaction_batch, [&p](store::interaction const&, std::string_view) {
    return std::expected<std::string, store::error>{p.identifiers_()};
  });
  if (!expired) {
    return std::unexpected(store_error("expire interactions", expired.error().message()));
  }
  report.interactions_expired_ = expired->size();

  // 2. Leases before claims, so an expired activity is claimable again in this same pass.
  auto recovered = p.activities_->recover_expired(now);
  if (!recovered) {
    return std::unexpected(store_error("recover expired leases", recovered.error().message()));
  }
  report.leases_recovered_ = recovered->retryable_ + recovered->reconciliation_required_;
  if (p.after_recovery_) {
    p.after_recovery_(*recovered);
  }

  // Evaluation leases (ADR-0018): this worker's own first, so a slow evaluation here is never handed back below.
  if (auto renewed = p.workflow_worker_->renew_evaluation_leases(); !renewed) {
    return std::unexpected(store_error("renew evaluation leases", renewed.error().message()));
  }
  auto handed_back = p.workflow_worker_->recover_expired_evaluations();
  if (!handed_back) {
    return std::unexpected(store_error("recover expired evaluations", handed_back.error().message()));
  }
  report.evaluations_recovered_ = *handed_back;

  // 3. Timers.
  auto fired = p.activities_->fire_due_timers(now);
  if (!fired) {
    return std::unexpected(store_error("fire retry timers", fired.error().message()));
  }
  report.timers_fired_ = *fired;

  // 4. Admission.
  auto admitted = p.workflow_worker_->admit_pending();
  if (!admitted) {
    return std::unexpected(store_error("admit pending runs", admitted.error().message()));
  }
  report.admitted_ = *admitted;

  // 5 and 6. Dispatch, each up to its limit.
  while (p.workflow_worker_->active() < bounds.workflows_) {
    auto dispatched = p.workflow_worker_->dispatch_one(*_children);
    if (!dispatched) {
      return std::unexpected(store_error("dispatch an evaluation", dispatched.error().message()));
    }
    if (!*dispatched) {
      break;
    }
    ++report.evaluations_started_;
  }
  while (p.activity_worker_->active() < bounds.activities_) {
    auto dispatched = p.activity_worker_->dispatch_one(*_children);
    if (!dispatched) {
      return std::unexpected(store_error("dispatch an activity", dispatched.error().message()));
    }
    if (!*dispatched) {
      break;
    }
    ++report.activities_started_;
  }
  report.evaluations_in_flight_ = p.workflow_worker_->active();
  report.activities_in_flight_  = p.activity_worker_->active();

  auto activity_deadline = p.activities_->next_deadline();
  if (!activity_deadline) {
    return std::unexpected(store_error("read the next activity deadline", activity_deadline.error().message()));
  }
  auto interaction_expiry = p.interactions_->next_expiry();
  if (!interaction_expiry) {
    return std::unexpected(store_error("read the next interaction expiry", interaction_expiry.error().message()));
  }
  auto evaluation_expiry = p.workflows_->next_evaluation_lease_expiry(now);
  if (!evaluation_expiry) {
    return std::unexpected(store_error("read the next evaluation lease expiry", evaluation_expiry.error().message()));
  }
  report.next_deadline_ = *activity_deadline;
  // An evaluation lease held elsewhere is a deadline too: when it expires this process may take the run back. And
  // this worker's own leases are due for renewal a third of a lease before they would.
  for (auto const& candidate : {*interaction_expiry, *evaluation_expiry, p.workflow_worker_->next_lease_renewal()}) {
    if (candidate && (!report.next_deadline_ || *candidate < *report.next_deadline_)) {
      report.next_deadline_ = *candidate;
    }
  }
  return report;
}

auto scheduler::stop_children() -> async::task<std::optional<error>> {
  _children->request_stop();
  std::stop_source never;
  while (_children->active() != 0U) {
    // Yield behind queued child cancellation without advancing deterministic time.
    co_await async::sleep_for(std::chrono::milliseconds::zero(), never.get_token());
  }
  if (!_children->snapshot().failures_.empty()) {
    co_return error(error_code::child_failed, "an evaluation or activity child ended with an exception");
  }
  co_return std::nullopt;
}

auto scheduler::run(daemon_policy policy, std::function<void(pass_report const&)> observer)
    -> async::task<std::expected<void, error>> {
  if (_started) {
    co_return std::unexpected(error(error_code::invalid_configuration, "a scheduler runs its loop at most once"));
  }
  if (policy.limits_.workflows_ == 0U || policy.limits_.activities_ == 0U ||
      policy.fallback_interval_ <= std::chrono::milliseconds::zero()) {
    co_return std::unexpected(
        error(error_code::invalid_configuration, "a scheduler needs positive limits and a positive fallback interval"));
  }
  _started                = true;
  auto const cancellation = co_await async::current_stop_token();
  auto       wake         = _wake;

  std::optional<error> failure;
  {
    std::stop_callback   on_cancel(cancellation, [wake] { wake->wake(); });
    notify::registration on_commit;
    if (_parts.notifier_ != nullptr) {
      on_commit = _parts.notifier_->subscribe([wake](std::string_view, std::uint64_t) { wake->wake(); });
    }
    while (!cancellation.stop_requested()) {
      if (!_children->snapshot().failures_.empty()) {
        failure = error(error_code::child_failed, "an evaluation or activity child ended with an exception");
        break;
      }
      auto const woken  = wake->arm();
      auto       report = pass(policy.limits_);
      if (!report) {
        failure = std::move(report.error());
        break;
      }
      if (observer) {
        observer(*report);
      }
      auto sleep = policy.fallback_interval_;
      if (report->next_deadline_) {
        auto const until = std::chrono::duration_cast<std::chrono::milliseconds>(*report->next_deadline_ - _parts.clock_());
        // A deadline already past was not acted on by this pass (its run is held, say): back off.
        sleep = until <= std::chrono::milliseconds::zero() ? minimum_sleep : std::min(until, policy.fallback_interval_);
      }
      co_await async::sleep_for(sleep, woken);
    }
    // on_commit unsubscribes here, waiting for any callback still running.
  }
  auto const stopped = co_await stop_children();
  if (failure) {
    co_return std::unexpected(std::move(*failure));
  }
  if (stopped) {
    co_return std::unexpected(*stopped);
  }
  co_return std::expected<void, error>{};
}

auto scheduler::wake() -> void {
  _wake->wake();
}

auto scheduler::passes_begun() const noexcept -> std::uint64_t {
  return _passes->load(std::memory_order_seq_cst);
}

auto scheduler::child_failed() const -> bool {
  return !_children->snapshot().failures_.empty();
}

auto scheduler::in_flight() const noexcept -> std::size_t {
  return _parts.workflow_worker_->active() + _parts.activity_worker_->active();
}

} // namespace centurion::engine::scheduler
