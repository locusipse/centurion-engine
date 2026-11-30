/// @file
/// @brief Implements the runtime composition, recovery and run-control reconciliation.
module centurion.engine.runtime;

import std;
import centurion.engine.async;
import centurion.engine.crypto;
import centurion.engine.log;
import centurion.engine.lua;
import centurion.engine.notify;

namespace centurion::engine::runtime {

auto utc_now() -> store::timestamp {
  return std::chrono::time_point_cast<std::chrono::milliseconds>(std::chrono::system_clock::now());
}

auto settled(store::run_status status) noexcept -> bool {
  switch (status) {
  case store::run_status::completed:
  case store::run_status::failed:
  case store::run_status::cancelled:
  case store::run_status::nondeterministic:
  case store::run_status::waiting_user:
  case store::run_status::paused:
    return true;
  default:
    return false;
  }
}

// ---------------------------------------------------------------------------
// recovery and control (moved from Centurion's runtime supervision partition)

auto recover_workflows(store::workflow_repository& workflows, const std::function<std::string()>& identifiers,
                       const std::function<store::timestamp()>& now) -> std::expected<recovery_summary, store::error> {
  auto runs = workflows.non_terminal_runs();
  if (!runs) {
    return std::unexpected(std::move(runs.error()));
  }
  recovery_summary summary{.scanned_ = runs->size()};
  auto const       transition = [&](store::workflow_run const& run, store::run_status target, std::string_view event_type,
                                    std::optional<std::string> error_json, std::string payload) {
    return workflows.transition_run(store::run_transition{
        .run_id_             = run.id_,
        .expected_status_    = run.status_,
        .expected_sequence_  = run.last_event_sequence_,
        .target_status_      = target,
        .result_json_        = std::nullopt,
        .error_json_         = std::move(error_json),
        .event_id_           = identifiers(),
        .event_type_         = std::string{event_type},
        .command_key_        = std::nullopt,
        .activity_id_        = std::nullopt,
        .causation_event_id_ = std::nullopt,
        .correlation_id_     = run.root_run_id_,
        .payload_json_       = std::move(payload),
        .created_at_         = now(),
    });
  };
  for (auto& run : *runs) {
    if (run.control_intent_) {
      ++summary.deferred_;
      continue;
    }
    if (run.status_ == store::run_status::running) {
      auto suspended =
          transition(run, store::run_status::suspended, "workflow.suspended",
                     R"json({"class":"daemon_restart","message":"workflow evaluation was interrupted","schema_version":1})json",
                     R"json({"reason":"daemon_restart","schema_version":1})json");
      if (!suspended) {
        return std::unexpected(std::move(suspended.error()));
      }
      run = std::move(*suspended);
      ++summary.interrupted_;
    }
    if (run.status_ == store::run_status::suspended && run.auto_resume_) {
      auto resumed = transition(run, store::run_status::runnable, "workflow.resumed", std::nullopt,
                                R"json({"reason":"daemon_restart","schema_version":1})json");
      if (!resumed) {
        return std::unexpected(std::move(resumed.error()));
      }
      run = std::move(*resumed);
      ++summary.resumed_;
    }
    if (run.status_ == store::run_status::pending) {
      auto admitted = transition(run, store::run_status::runnable, "workflow.status_changed", std::nullopt, "{}");
      if (!admitted) {
        return std::unexpected(std::move(admitted.error()));
      }
      run = std::move(*admitted);
      ++summary.admitted_;
    }
    if (run.status_ == store::run_status::runnable) {
      ++summary.runnable_;
    } else {
      ++summary.deferred_;
    }
  }
  return summary;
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
// the runtime

/// @cond internal
struct runtime::state {
  runtime_options                                options;
  crypto::uuid_v7_source                         uuids;
  std::function<std::string()>                   identifiers;
  std::function<store::timestamp()>              clock{utc_now};
  store::database                                database;
  notify::run_notifier                           notifier;
  std::unique_ptr<store::workflow_repository>    workflows;
  std::unique_ptr<store::activity_repository>    activities;
  std::unique_ptr<store::run_control_repository> controls;
  std::unique_ptr<store::interaction_repository> interactions;
  std::unique_ptr<store::bundle_repository>      bundles;
  workflow::evaluator_registry                   evaluators;
  activity::activity_registry                    activity_registry;
  std::unique_ptr<workflow::workflow_worker>     workflow_worker;
  std::unique_ptr<activity::activity_worker>     activity_worker;
  std::string                                    default_engine_version;
  std::unique_ptr<async::thread_executor>        executor;
  std::unique_ptr<workflow::workflow_supervisor> workflow_supervisor;
  std::unique_ptr<activity::activity_supervisor> activity_supervisor;
  std::unique_ptr<async::task_scope>             scope;
  std::mutex                                     outcome_mutex;
  std::optional<std::string>                     supervisor_failure;

  explicit state(runtime_options configured, store::database opened)
      : options(std::move(configured)), database(std::move(opened)) {
    identifiers = [this] { return uuids(); };
  }
};
/// @endcond

namespace {

auto run_activity_supervisor(activity::activity_supervisor& supervisor, std::mutex& mutex, std::optional<std::string>& failure)
    -> async::task<void> {
  auto result = co_await supervisor.run();
  if (!result) {
    std::scoped_lock lock(mutex);
    failure = std::format("activity supervisor: {}", result.error().message());
  }
}

auto run_workflow_supervisor(workflow::workflow_supervisor& supervisor, std::mutex& mutex, std::optional<std::string>& failure)
    -> async::task<void> {
  auto result = co_await supervisor.run();
  if (!result) {
    std::scoped_lock lock(mutex);
    failure = std::format("workflow supervisor: {}", result.error().message());
  }
}

auto settle_recovered_activities(store::activity_repository& activities, const std::function<std::string()>& identifiers,
                                 store::activity_recovery const& recovered) -> void {
  if (recovered.retryable_ != 0U || recovered.reconciliation_required_ != 0U) {
    log::info("activity recovery: {} returned to pending, {} awaiting reconciliation", recovered.retryable_,
              recovered.reconciliation_required_);
  }
  auto settled_activities = extension::reconcile_recovered_activities(activities, identifiers, utc_now(), 64U);
  if (!settled_activities) {
    log::warn("extension reconciliation could not read parked activities: {}", settled_activities.error().message());
  }
}

} // namespace

runtime::runtime(std::unique_ptr<state> composed) : _state(std::move(composed)) {
}

runtime::~runtime() {
  if (_state) {
    static_cast<void>(stop());
  }
}

runtime::runtime(runtime&& other) noexcept                    = default;
auto runtime::operator=(runtime&& other) noexcept -> runtime& = default;

auto runtime::open(runtime_options options) -> std::expected<runtime, error> {
  auto opened = store::database::open(options.database_);
  if (!opened) {
    return std::unexpected(error(error_code::open, std::string(opened.error().message())));
  }
  if (auto migrated = store::migrate(*opened); !migrated) {
    return std::unexpected(error(error_code::open, std::format("migrate: {}", migrated.error().message())));
  }
  auto  composed = std::make_unique<state>(std::move(options), std::move(*opened));
  auto& s        = *composed;
  auto  hook = [notifier = &s.notifier](std::string_view run_id, std::uint64_t sequence) { notifier->publish(run_id, sequence); };
  s.workflows    = std::make_unique<store::workflow_repository>(s.database, hook);
  s.activities   = std::make_unique<store::activity_repository>(s.database, hook);
  s.controls     = std::make_unique<store::run_control_repository>(s.database, hook);
  s.interactions = std::make_unique<store::interaction_repository>(s.database, hook);
  s.bundles      = std::make_unique<store::bundle_repository>(s.database);

  auto const register_lua = [&s](lua::host_api                                   api,
                                 std::expected<workflow::evaluator, std::string> evaluator) -> std::expected<void, error> {
    if (!evaluator) {
      return std::unexpected(error(error_code::registration, evaluator.error()));
    }
    auto registered = s.evaluators.register_evaluator(workflow::evaluator_registration{
        .engine_version_ = std::string(lua::engine_version(api)), .handler_ = std::move(*evaluator)});
    if (!registered) {
      return std::unexpected(error(error_code::registration, std::string(registered.error().message())));
    }
    s.default_engine_version = std::string(lua::engine_version(api));
    return {};
  };
  for (auto const api : {lua::host_api::completion_v0, lua::host_api::durable_v1, lua::host_api::durable_v2}) {
    if (auto registered = register_lua(api, lua::make_evaluator(api)); !registered) {
      return std::unexpected(std::move(registered.error()));
    }
  }

  // Consumer extensions (Centurion ADR-0052): record each frozen contract before adapting it, adapt
  // the registry into the activity registry, register the contract-resolving host surfaces, and claim
  // only the contracts this process can resolve.
  std::optional<std::vector<std::string>> resolvable_contracts;
  if (s.options.extensions_) {
    auto const& extensions   = *s.options.extensions_;
    auto        contract_ids = extension::record_contract_ids(extensions, *s.activities, s.identifiers, utc_now());
    if (!contract_ids) {
      return std::unexpected(
          error(error_code::registration, std::format("record extension contracts: {}", contract_ids.error().message())));
    }
    resolvable_contracts.emplace();
    for (auto const& [qualified_name, contract_id] : *contract_ids) {
      auto adapted = extensions.adapt(qualified_name);
      if (!adapted) {
        return std::unexpected(
            error(error_code::registration, std::format("adapt extension {}: {}", qualified_name, adapted.error().message())));
      }
      if (auto registered = s.activity_registry.register_activity(std::move(*adapted)); !registered) {
        return std::unexpected(error(error_code::registration,
                                     std::format("register extension {}: {}", qualified_name, registered.error().message())));
      }
      resolvable_contracts->push_back(contract_id);
    }
    for (auto const api : {lua::host_api::durable_v3, lua::host_api::durable_v4}) {
      if (auto registered = register_lua(api, lua::make_evaluator(api, lua::make_contract_resolver(extensions, *contract_ids)));
          !registered) {
        return std::unexpected(std::move(registered.error()));
      }
    }
  }

  auto workflow_worker =
      workflow::workflow_worker::create(*s.workflows, *s.activities, s.evaluators, s.clock, s.identifiers, s.interactions.get());
  if (!workflow_worker) {
    return std::unexpected(error(error_code::registration, std::string(workflow_worker.error().message())));
  }
  s.workflow_worker    = std::make_unique<workflow::workflow_worker>(std::move(*workflow_worker));
  auto activity_worker = activity::activity_worker::create(
      *s.activities, s.activity_registry,
      activity::worker_config{
          .worker_id_          = s.options.worker_id_,
          .lease_duration_     = s.options.lease_duration_,
          .heartbeat_interval_ = s.options.heartbeat_interval_,
          .resolvable_contracts_ =
              resolvable_contracts
                  ? std::function<std::vector<std::string>()>{[contracts = *resolvable_contracts] { return contracts; }}
                  : std::function<std::vector<std::string>()>{},
      },
      s.clock, s.identifiers);
  if (!activity_worker) {
    return std::unexpected(error(error_code::registration, std::string(activity_worker.error().message())));
  }
  s.activity_worker = std::make_unique<activity::activity_worker>(std::move(*activity_worker));
  return runtime(std::move(composed));
}

auto runtime::recover() -> std::expected<recovery_summary, error> {
  auto& s         = *_state;
  auto  recovered = recover_workflows(*s.workflows, s.identifiers, s.clock);
  if (!recovered) {
    return std::unexpected(error(error_code::recovery, std::string(recovered.error().message())));
  }
  auto expired = s.activities->recover_expired(utc_now());
  if (!expired) {
    return std::unexpected(error(error_code::recovery, std::string(expired.error().message())));
  }
  settle_recovered_activities(*s.activities, s.identifiers, *expired);
  if (auto fired = s.activities->fire_due_timers(utc_now()); !fired) {
    return std::unexpected(error(error_code::recovery, std::string(fired.error().message())));
  }
  return *recovered;
}

auto runtime::start() -> std::expected<void, error> {
  auto& s = *_state;
  if (s.scope) {
    return {};
  }
  s.executor               = std::make_unique<async::thread_executor>();
  auto activity_supervisor = activity::activity_supervisor::create(
      *s.activities, *s.activity_worker,
      activity::supervisor_config{
          .max_concurrency_ = s.options.activity_concurrency_,
          .poll_interval_   = s.options.poll_interval_,
          .after_recovery_ =
              [&s](store::activity_recovery recovered) { settle_recovered_activities(*s.activities, s.identifiers, recovered); }},
      s.clock, *s.executor);
  if (!activity_supervisor) {
    return std::unexpected(error(error_code::execution, std::string(activity_supervisor.error().message())));
  }
  s.activity_supervisor    = std::make_unique<activity::activity_supervisor>(std::move(*activity_supervisor));
  auto workflow_supervisor = workflow::workflow_supervisor::create(
      *s.workflow_worker,
      workflow::supervisor_config{
          .max_concurrency_   = s.options.workflow_concurrency_,
          .poll_interval_     = s.options.poll_interval_,
          .notifier_          = &s.notifier,
          .control_reconcile_ = [&s]() -> std::expected<void, std::string> {
            if (auto controlled =
                    reconcile_run_controls(*s.controls, *s.workflow_worker, *s.activity_worker, s.identifiers, s.clock);
                !controlled) {
              return controlled;
            }
            if (auto recovered = s.interactions->pending_for_recovery(100); !recovered) {
              return std::unexpected(std::string(recovered.error().message()));
            }
            auto expired = s.interactions->expire_due(utc_now(), 100, [&s](store::interaction const&, std::string_view) {
              return std::expected<std::string, store::error>{s.identifiers()};
            });
            if (!expired) {
              return std::unexpected(std::string(expired.error().message()));
            }
            return {};
          },
      },
      *s.executor);
  if (!workflow_supervisor) {
    return std::unexpected(error(error_code::execution, std::string(workflow_supervisor.error().message())));
  }
  s.workflow_supervisor = std::make_unique<workflow::workflow_supervisor>(std::move(*workflow_supervisor));
  s.scope               = std::make_unique<async::task_scope>(*s.executor);
  if (!s.scope->spawn(run_activity_supervisor(*s.activity_supervisor, s.outcome_mutex, s.supervisor_failure)) ||
      !s.scope->spawn(run_workflow_supervisor(*s.workflow_supervisor, s.outcome_mutex, s.supervisor_failure))) {
    return std::unexpected(error(error_code::execution, "the runtime scope refused a supervisor"));
  }
  return {};
}

auto runtime::stop() -> std::expected<void, error> {
  auto& s = *_state;
  if (!s.scope) {
    return {};
  }
  s.workflows->clear_event_hook();
  s.activities->clear_event_hook();
  s.controls->clear_event_hook();
  s.interactions->clear_event_hook();
  s.notifier.quiesce();
  s.scope->request_stop();
  auto joined = s.scope->join();
  s.scope.reset();
  s.workflow_supervisor.reset();
  s.activity_supervisor.reset();
  s.executor.reset();
  if (!joined.failures_.empty()) {
    return std::unexpected(error(error_code::shutdown, "a supervisor ended with an exception"));
  }
  std::scoped_lock lock(s.outcome_mutex);
  if (s.supervisor_failure) {
    return std::unexpected(error(error_code::shutdown, *s.supervisor_failure));
  }
  return {};
}

auto runtime::running() const noexcept -> bool {
  return _state && _state->scope != nullptr;
}

auto runtime::wait_until_settled(std::string_view run_id, std::chrono::milliseconds timeout)
    -> std::expected<store::workflow_run, error> {
  auto const deadline = std::chrono::steady_clock::now() + timeout;
  while (true) {
    auto run = _state->workflows->run(run_id);
    if (!run) {
      return std::unexpected(error(error_code::store, std::string(run.error().message())));
    }
    if (!*run) {
      return std::unexpected(error(error_code::not_found, std::format("workflow run {} does not exist", run_id)));
    }
    if (settled((**run).status_)) {
      return std::move(**run);
    }
    if (std::chrono::steady_clock::now() >= deadline) {
      return std::unexpected(error(error_code::timeout, std::format("workflow run {} did not settle in time", run_id)));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds{20});
  }
}

auto runtime::replay(std::string_view run_id, std::optional<std::string> source)
    -> std::expected<workflow::replay_report, error> {
  auto&                                                                  s = *_state;
  std::optional<std::expected<workflow::replay_report, workflow::error>> outcome;
  async::manual_executor                                                 executor;
  {
    async::task_scope scope(executor);
    auto              body = [&]() -> async::task<void> {
      outcome =
          co_await workflow::replay(*s.workflows, *s.activities, s.interactions.get(), s.evaluators, run_id, std::move(source));
    };
    if (!scope.spawn(body())) {
      return std::unexpected(error(error_code::execution, "the replay scope refused the evaluation"));
    }
    executor.run_until_idle();
    if (auto joined = scope.join(); !joined.failures_.empty()) {
      return std::unexpected(error(error_code::execution, "the replay evaluation ended with an exception"));
    }
  }
  if (!outcome) {
    return std::unexpected(error(error_code::execution, "the replay evaluation did not finish"));
  }
  if (!*outcome) {
    return std::unexpected(error(error_code::invalid, std::string(outcome->error().message())));
  }
  return std::move(**outcome);
}

auto runtime::database() noexcept -> store::database& {
  return _state->database;
}

auto runtime::workflows() noexcept -> store::workflow_repository& {
  return *_state->workflows;
}

auto runtime::activities() noexcept -> store::activity_repository& {
  return *_state->activities;
}

auto runtime::controls() noexcept -> store::run_control_repository& {
  return *_state->controls;
}

auto runtime::interactions() noexcept -> store::interaction_repository& {
  return *_state->interactions;
}

auto runtime::bundles() noexcept -> store::bundle_repository& {
  return *_state->bundles;
}

auto runtime::evaluators() noexcept -> workflow::evaluator_registry& {
  return _state->evaluators;
}

auto runtime::new_identifier() -> std::string {
  return _state->uuids();
}

auto runtime::default_engine_version() const -> std::string {
  return _state->default_engine_version;
}

} // namespace centurion::engine::runtime
