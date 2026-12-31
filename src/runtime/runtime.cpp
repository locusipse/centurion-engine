/// @file
/// @brief Implements the runtime composition, recovery, and starting and stopping the scheduler.
module centurion.engine.runtime;

import std;
import centurion.engine.async;
import centurion.engine.crypto;
import centurion.engine.log;
import centurion.engine.json;
import centurion.engine.lua;
import centurion.engine.notify;
import centurion.engine.telemetry;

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
// recovery (moved from Centurion's runtime supervision partition)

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
  auto const started = now();
  for (auto& run : *runs) {
    if (run.control_intent_) {
      ++summary.deferred_;
      continue;
    }
    // A live evaluation lease means another process is evaluating this run. Leave it to that process; if
    // it has died, a scheduler pass takes the run back once the lease expires.
    if (run.status_ == store::run_status::running && run.evaluation_lease_expires_at_ &&
        *run.evaluation_lease_expires_at_ > started) {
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

// ---------------------------------------------------------------------------
// the runtime

/// @cond internal
// A watched run as the pass callback read it: the run, or nothing when it doesn't exist, or the store's
// error; and, when the pass was idle with the run unsettled, why nothing here can move it.
struct run_reading {
  std::uint64_t                                                  ordinal_{};
  std::expected<std::optional<store::workflow_run>, std::string> run_;
  std::string                                                    blocked_reason_;
};
/// @endcond

/// @cond internal
struct runtime::state {
  // Lua activities: an attempt starts on `lua_home`, where its capability calls run, and its Lua runs on
  // `lua_threads`, which it blocks. Declared first, so they are destroyed after everything that posts to them.
  std::unique_ptr<async::thread_executor>   lua_home_;
  std::unique_ptr<async::blocking_executor> lua_threads_;
  // The same for slots' code, started at the first call of one.
  std::once_flag                            slot_started_;
  std::unique_ptr<async::thread_executor>   slot_home_;
  std::unique_ptr<async::blocking_executor> slot_threads_;
  // And for the activities of bundles' own.
  std::once_flag                            bundle_activities_started_;
  std::unique_ptr<async::thread_executor>   bundle_home_;
  std::unique_ptr<async::blocking_executor> bundle_threads_;
  // Values of finished capability calls whose record isn't the value, for retries in this process.
  capability::value_memory                       values_;
  runtime_options                                options_;
  crypto::uuid_v7_source                         uuids_;
  std::function<std::string()>                   identifiers_;
  std::function<store::timestamp()>              clock_override_;
  std::function<store::timestamp()>              clock_;
  store::database                                database_;
  notify::run_notifier                           notifier_;
  std::unique_ptr<store::workflow_repository>    workflows_;
  std::unique_ptr<store::activity_repository>    activities_;
  std::unique_ptr<store::run_control_repository> controls_;
  std::unique_ptr<store::interaction_repository> interactions_;
  std::unique_ptr<store::bundle_repository>      bundles_;
  std::unique_ptr<store::effect_repository>      effects_;
  workflow::evaluator_registry                   evaluators_;
  capability::registry                           capabilities_;
  activity::activity_registry                    activity_registry_;
  std::unique_ptr<workflow::workflow_worker>     workflow_worker_;
  std::unique_ptr<activity::activity_worker>     activity_worker_;
  std::unique_ptr<store::pool_repository>        pools_;
  std::string                                    default_engine_version_;
  std::vector<std::string>                       resolvable_contracts_;
  std::vector<std::string>                       contract_names_; // the extension contracts served, sorted
  std::unique_ptr<async::thread_executor>        executor_;
  std::unique_ptr<scheduler::scheduler>          scheduler_;
  std::unique_ptr<async::task_scope>             scope_;
  // Whether the scheduler's thread runs passes: cleared when it ends on an error. Atomic, as another thread may ask.
  std::atomic_bool           scheduling_{false};
  std::mutex                 outcome_mutex_;
  std::optional<std::string> scheduler_failure_;
  // Work posted to run on the scheduler's thread between passes (`post`), while the loop accepts it.
  std::mutex                        jobs_mutex_;
  std::deque<std::function<void()>> jobs_;
  bool                              jobs_accepted_{};
  // The idle check's state, under `jobs_mutex_`: a post makes it busy at once.
  idle_state idleness_;
  // What `run_until_settled` watches: the latest pass, and whether the loop has ended.
  std::mutex                            watch_mutex_;
  std::condition_variable               watch_cv_;
  std::optional<scheduler::pass_report> latest_pass_;
  bool                                  loop_ended_{};
  // The runs waits are watching, with their waiter counts, and each one's reading from the latest pass.
  // The pass callback takes the readings on the scheduler's thread, never the waiter's.
  std::map<std::string, std::size_t, std::less<>> watched_;
  std::map<std::string, run_reading, std::less<>> readings_;
  // The `immediate` policy's executor and scheduler, kept between drains; declared in this order so
  // the scheduler, whose children run on the executor, is destroyed first.
  std::unique_ptr<async::manual_executor> manual_;
  std::unique_ptr<scheduler::scheduler>   immediate_;
  std::optional<store::timestamp>         manual_epoch_;
  // The next time the scheduler's thread samples the backlog gauges; touched only by that thread.
  std::chrono::steady_clock::time_point next_gauge_sample_{};

  explicit state(runtime_options configured, store::database opened)
      : options_(std::move(configured)), database_(std::move(opened)) {
    identifiers_ = [this] { return uuids_(); };
    // Everything that reads time reads it through here, so `drain` can lend the caller's clock.
    clock_ = [this] { return clock_override_ ? clock_override_() : utc_now(); };
  }
};
/// @endcond

namespace {

auto write_refused() -> error {
  return error(error_code::read_only, "the database is open for reading only");
}

constexpr log::logger runtime_log{"engine.runtime"};

auto settle_recovered_activities(store::activity_repository& activities, const std::function<std::string()>& identifiers,
                                 store::activity_recovery const& recovered) -> void;

auto count_recovered(std::string_view kind, std::size_t count) -> void {
  if (count != 0U) {
    telemetry::emit(telemetry::metric_point{.name_       = "engine.activities.recovered",
                                            .unit_       = "{activity}",
                                            .instrument_ = telemetry::instrument::counter,
                                            .value_      = static_cast<double>(count),
                                            .attributes_ = {telemetry::attribute{.key_ = "kind", .value_ = std::string{kind}}},
                                            .time_       = std::chrono::system_clock::now()});
  }
}

auto settle_recovered_activities(store::activity_repository& activities, const std::function<std::string()>& identifiers,
                                 store::activity_recovery const& recovered) -> void {
  if (recovered.retryable_ != 0U || recovered.reconciliation_required_ != 0U) {
    runtime_log.info("activities recovered", {{"returned_to_pending", recovered.retryable_},
                                              {"awaiting_reconciliation", recovered.reconciliation_required_}});
    count_recovered("returned_to_pending", recovered.retryable_);
    count_recovered("parked", recovered.reconciliation_required_);
  }
  auto settled_activities = extension::reconcile_recovered_activities(activities, identifiers, utc_now(), 64U);
  if (!settled_activities) {
    runtime_log.warn("parked activities not read for extension reconciliation",
                     {{"error_code", store::code_name(settled_activities.error().code())},
                      log::field::local("error", settled_activities.error().message())});
  }
}

} // namespace

/// @cond internal
struct internals {
  // A run's frozen definition, as a capability sees it.
  static auto definition_of(runtime::state& s, std::string const& definition_id)
      -> std::expected<capability::caller_definition, error> {
    auto definition = s.workflows_->definition(definition_id);
    if (!definition || !*definition) {
      return std::unexpected(error(error_code::store, "the run's definition can't be read"));
    }
    return capability::caller_definition{.definition_id_ = (*definition)->id_,
                                         .name_          = (*definition)->name_,
                                         .version_       = (*definition)->version_,
                                         .source_sha256_ = (*definition)->source_sha256_,
                                         .origin_        = (*definition)->origin_};
  }

  // An attempt's capability calls, over the run's grants. Reads the store: call it where the store
  // is used.
  static auto calls_for(runtime::state& s, store::activity_claim const& claim, std::stop_token cancellation,
                        async::executor* store_executor) -> std::expected<capability::attempt_calls, error> {
    auto grants = s.workflows_->grants(claim.activity_.run_id_);
    if (!grants) {
      return std::unexpected(
          error(error_code::store, std::format("the run's grants can't be read: {}", grants.error().message())));
    }
    // Who calls: the run's root and its frozen definition, read from what the run already holds.
    auto run = s.workflows_->run(claim.activity_.run_id_);
    if (!run || !*run) {
      return std::unexpected(error(error_code::store, "the run's projection can't be read"));
    }
    auto caller = definition_of(s, (*run)->definition_id_);
    if (!caller) {
      return std::unexpected(std::move(caller.error()));
    }
    // Who fixed the grants: the root of the lineage whose start chose them. A child and a continued run hold
    // their root's grants; a run started with `workflow.start` is a root of its own but holds a subset of its starter's,
    // so follow the starter's lineage until a run that nobody started.
    auto source = **run;
    for (;;) {
      auto root = s.workflows_->run(source.root_run_id_);
      if (!root || !*root) {
        return std::unexpected(error(error_code::store, "the run's root can't be read"));
      }
      source       = std::move(**root);
      auto starter = s.workflows_->started_by(source.id_);
      if (!starter) {
        return std::unexpected(error(error_code::store, "the run's starter can't be read"));
      }
      if (!*starter) {
        break;
      }
      auto starting = s.workflows_->run(**starter);
      if (!starting || !*starting) {
        return std::unexpected(error(error_code::store, "the run's starter can't be read"));
      }
      source = std::move(**starting);
    }
    auto granted_by = definition_of(s, source.definition_id_);
    if (!granted_by) {
      return std::unexpected(std::move(granted_by.error()));
    }
    return capability::attempt_calls(
        s.capabilities_, *s.effects_,
        capability::attempt_scope{.run_id_         = claim.activity_.run_id_,
                                  .root_run_id_    = (*run)->root_run_id_,
                                  .caller_         = std::move(*caller),
                                  .granted_by_     = std::move(*granted_by),
                                  .activity_id_    = claim.activity_.id_,
                                  .activity_type_  = claim.activity_.activity_type_,
                                  .attempt_id_     = claim.attempt_.id_,
                                  .grants_         = std::move(*grants),
                                  .cancellation_   = std::move(cancellation),
                                  .deadline_       = std::nullopt,
                                  .store_executor_ = store_executor},
        [] { return std::chrono::time_point_cast<std::chrono::milliseconds>(std::chrono::system_clock::now()); },
        std::addressof(s.values_));
  }

  static auto store_executor(runtime::state& s) -> async::executor* {
    // The scheduler's thread while it runs, else the drain's executor, which the draining thread runs.
    if (s.executor_) {
      return s.executor_.get();
    }
    return s.manual_.get();
  }

  // Runs a capability call on @p target and blocks the calling thread until it is done: a Lua activity's thread blocks
  // on each call while the call runs on the activity's executor. A capability that throws has an outcome nobody saw,
  // so the call fails retryable and its record stays `started`: a retry applies the call's rule.
  static auto block_on(async::executor& target, async::task<capability::call_outcome> work) -> capability::call_outcome {
    std::optional<capability::call_outcome> out;
    auto                                    thrown = std::string{};
    {
      async::task_scope scope(target);
      if (!scope.spawn(deliver(std::move(work), out))) {
        return std::unexpected(
            capability::capability_failure{.code_ = "cancelled", .message_ = "the runtime is stopping", .retryable_ = true});
      }
      for (auto const& failure : scope.join().failures_) {
        try {
          std::rethrow_exception(failure);
        } catch (std::exception const& raised) {
          thrown = raised.what();
        } catch (...) {
          thrown = "a non-standard exception";
        }
      }
    }
    if (out) {
      return std::move(*out);
    }
    return std::unexpected(capability::capability_failure{
        .code_ = "capability_error", .message_ = std::format("the capability threw: {}", thrown), .retryable_ = true});
  }

  template <typename T> static auto deliver(async::task<T> work, std::optional<T>& out) -> async::task<void> {
    out = co_await std::move(work);
  }

  // Runs @p work against the store from its executor, and returns to the caller's.
  template <typename Work> static auto on_store(async::executor* store, Work work) -> async::task<std::invoke_result_t<Work&>> {
    if (store == nullptr) {
      co_return work();
    }
    co_await async::resume_on(*store);
    auto result = work();
    co_await async::reschedule();
    co_return result;
  }

  static auto failed(std::string_view code, std::string message, bool retryable) -> activity::execution_result {
    auto failure = capability::capability_failure{.code_ = std::string(code), .message_ = message, .retryable_ = retryable};
    return activity::execution_result{.status_        = activity::execution_status::failed,
                                      .result_json_   = std::nullopt,
                                      .error_class_   = std::string(code),
                                      .error_message_ = std::move(message),
                                      .error_json_    = capability::failure_json(failure),
                                      .retry_after_   = std::nullopt};
  }

  // One attempt of a Lua activity: pin its code, then run it on a Lua thread over the attempt's calls.
  class lua_handler final : public extension::activity_handler {
    runtime::state*                _state;
    extension::lua_activity_source _source;

  public:
    // Runs one attempt's pinned code on a thread of @p threads, its capability calls running on @p home.
    static auto run_pinned(activity::activity_context const& context, store::lua_activity_code pinned,
                           lua::activity_limits limits, capability::attempt_calls calls,
                           std::optional<store::effect_settings> settings, async::executor& home, async::executor& threads,
                           std::string chunk = "activity") -> async::task<activity::execution_result> {
      auto bridge = lua::activity_bridge{
          .call_ = [&](std::string const& name, json::value input,
                       capability::call_options const& options) { return block_on(home, calls.call(name, input, options)); },
          .record_checked_ = [&](std::string const& name, json::value input,
                                 json::value value) { return block_on(home, calls.record_checked(name, input, value)); },
      };
      // The Lua runs on its own thread and blocks there on each call; the calls run here, on the home executor.
      co_await async::resume_on(threads);
      auto outcome =
          lua::run_activity(pinned, context.claim_.activity_.input_json_, bridge, limits, context.cancellation_, chunk);
      co_await async::reschedule();

      switch (outcome.ending_) {
      case lua::activity_ending::succeeded:
        co_return activity::execution_result{.status_        = activity::execution_status::succeeded,
                                             .result_json_   = std::move(outcome.result_json_),
                                             .error_class_   = {},
                                             .error_message_ = {},
                                             .error_json_    = std::nullopt,
                                             .retry_after_   = std::nullopt};
      case lua::activity_ending::failed: {
        auto parsed = json::document::parse(outcome.error_json_);
        auto code   = std::string{"activity_error"};
        auto text   = std::string{};
        if (parsed) {
          if (auto field = parsed->root().at_key("code"); field) {
            code = std::string(field->get<std::string_view>().value_or("activity_error"));
          }
          if (auto field = parsed->root().at_key("message"); field) {
            text = std::string(field->get<std::string_view>().value_or(""));
          }
        }
        co_return activity::execution_result{.status_        = activity::execution_status::failed,
                                             .result_json_   = std::nullopt,
                                             .error_class_   = std::move(code),
                                             .error_message_ = std::move(text),
                                             .error_json_    = std::move(outcome.error_json_),
                                             .retry_after_   = std::nullopt};
      }
      case lua::activity_ending::unclear:
        break;
      }
      // An unclear once call without a check parks the activity for its run's owner, or fails it.
      if (outcome.unclear_ == store::unclear_call::fail) {
        co_return failed("effect_outcome_unknown", "a once call's outcome is unclear, and the run fails such calls", false);
      }
      auto parked = failed("outcome_unclear", "a once call's outcome is unclear: the activity waits for its run's owner", false);
      parked.error_json_   = std::move(outcome.unclear_json_);
      parked.park_         = true;
      parked.park_timeout_ = settings->park_timeout_;
      co_return parked;
    }

    lua_handler(runtime::state& s, extension::lua_activity_source source)
        : _state(std::addressof(s)), _source(std::move(source)) {
    }

    auto execute(async::task_scope&, activity::activity_context context) -> async::task<activity::execution_result> override {
      auto& s     = *_state;
      auto* store = store_executor(s);
      auto  calls = co_await on_store(store, [&] { return calls_for(s, context.claim_, context.cancellation_, store); });
      if (!calls) {
        co_return failed("effect_log_unavailable", std::string(calls.error().message()), true);
      }
      auto offered =
          store::lua_activity_code{.surface_ = _source.surface_, .source_ = _source.source_, .modules_ = _source.modules_};
      for (auto const& module : s.options_.lua_modules_) {
        if (!std::ranges::contains(offered.modules_, module.name_, &store::definition_module::name_)) {
          offered.modules_.push_back(store::definition_module{
              .name_ = module.name_, .source_sha256_ = crypto::sha256_hex(module.source_), .source_ = module.source_});
        }
      }
      std::ranges::sort(offered.modules_, {}, &store::definition_module::name_);
      auto const& activity_id = context.claim_.activity_.id_;
      auto        pinned = co_await on_store(store, [&] { return s.effects_->pin_lua_code(activity_id, offered, s.clock_()); });
      if (!pinned) {
        co_return failed("effect_log_unavailable",
                         std::format("the activity's code can't be pinned: {}", pinned.error().message()), true);
      }
      auto settings = co_await calls->settings();
      if (!settings) {
        co_return failed("effect_log_unavailable", "the run's effect settings can't be read", true);
      }

      auto const limits = lua::activity_limits{
          .memory_bytes_ = _source.memory_bytes_ != 0U ? _source.memory_bytes_ : lua::activity_limits{}.memory_bytes_,
          .instructions_ = _source.instructions_ != 0U ? _source.instructions_ : lua::activity_limits{}.instructions_,
      };
      co_return co_await run_pinned(context, std::move(*pinned), limits, std::move(*calls), std::move(settings), *s.lua_home_,
                                    *s.lua_threads_);
    }
  };

  // One attempt of a call of a bundle's own Lua activity: the file its manifest names, from the frozen definition.
  class bundle_activity_handler final {
  public:
    static auto execute(runtime::state& s, activity::activity_context context) -> async::task<activity::execution_result> {
      auto*      store  = store_executor(s);
      auto const run_id = context.claim_.activity_.run_id_;
      auto       name   = std::string{};
      auto       input  = std::optional<std::string>{};
      if (auto const call = json::document::parse(context.claim_.activity_.input_json_)) {
        if (auto const named = call->root().at_key("step")) {
          name = std::string{named->get<std::string_view>().value_or("")};
        }
        if (auto const given = call->root().at_key("input")) {
          if (auto compact = json::minify(*given)) {
            input = std::move(*compact);
          }
        }
      }
      auto declared = co_await on_store(store, [&] { return s.workflows_->bundle_activities(run_id); });
      if (!declared) {
        co_return failed("effect_log_unavailable", "the bundle's activities can't be read", true);
      }
      auto const own = std::ranges::find(*declared, name, &store::bundle_activity::name_);
      if (own == declared->end() || !input) {
        co_return refused_by_host("step_unavailable", std::format("the run's bundle has no activity {}", name.substr(0, 64)));
      }
      if (!s.options_.runs_bundle_activities_) {
        co_return refused_by_host("bundle_activities_refused",
                                  std::format("step {}: this host runs no code of a bundle's own as an activity", name));
      }
      if (s.options_.bundle_activity_stand_in_) {
        auto answer = std::optional<activity::execution_result>{};
        auto thrown = std::optional<std::string>{};
        try {
          answer = s.options_.bundle_activity_stand_in_(
              bundle_activity_attempt{.context_ = context, .name_ = name, .input_json_ = *input});
        } catch (std::exception const& failure) {
          thrown = failure.what();
        } catch (...) {
          thrown = "no reason given";
        }
        if (thrown) {
          co_return failed("stand_in_failed",
                           lua::cut_error_text(std::format("step {}: the host's stand-in failed: {}", name, *thrown)), false);
        }
        if (answer) {
          co_return std::move(*answer);
        }
      }

      auto definition = co_await on_store(store, [&] { return definition_of(s, run_id); });
      if (!definition) {
        co_return failed("effect_log_unavailable", "the run's definition can't be read", true);
      }
      auto const file = std::ranges::find(definition->modules_, own->module_, &store::definition_module::name_);
      if (file == definition->modules_.end()) {
        co_return refused_by_host("step_unavailable", std::format("step {}: the bundle has no module {}", name, own->module_));
      }
      auto calls = co_await on_store(store, [&] { return calls_for(s, context.claim_, context.cancellation_, store); });
      if (!calls) {
        co_return failed("effect_log_unavailable", std::string(calls.error().message()), true);
      }
      auto const offered =
          store::lua_activity_code{.surface_ = own->surface_, .source_ = file->source_, .modules_ = definition->modules_};
      auto const& activity_id = context.claim_.activity_.id_;
      auto        pinned = co_await on_store(store, [&] { return s.effects_->pin_lua_code(activity_id, offered, s.clock_()); });
      if (!pinned) {
        co_return failed("effect_log_unavailable",
                         std::format("the activity's code can't be pinned: {}", pinned.error().message()), true);
      }
      auto settings = co_await calls->settings();
      if (!settings) {
        co_return failed("effect_log_unavailable", "the run's effect settings can't be read", true);
      }

      std::call_once(s.bundle_activities_started_, [&s] {
        s.bundle_home_    = std::make_unique<async::thread_executor>();
        s.bundle_threads_ = std::make_unique<async::blocking_executor>(async::blocking_executor_config{
            .worker_count_ = bundle_activity_concurrency, .queue_capacity_ = bundle_activity_concurrency});
      });
      auto attempt                         = context;
      attempt.claim_.activity_.input_json_ = *input;
      auto result = co_await lua_handler::run_pinned(attempt, std::move(*pinned), lua::activity_limits{}, std::move(*calls),
                                                     std::move(settings), *s.bundle_home_, *s.bundle_threads_, own->module_);
      if (result.status_ == activity::execution_status::failed && !result.park_) {
        name_the_step(result, name);
      }
      co_return result;
    }

  private:
    // A failure of the host's own that a workflow can't go on from: `try_activity` does not return it.
    static auto refused_by_host(std::string_view code, std::string message) -> activity::execution_result {
      auto         result = failed(code, std::move(message), false);
      json::writer out;
      out.begin_object();
      out.key("code").value(code);
      out.key("message").value(std::string_view{result.error_message_});
      out.key("retryable").value(false);
      out.key("fatal").value(true);
      out.end_object();
      if (auto written = out.finish()) {
        result.error_json_ = std::move(*written);
      }
      return result;
    }

    // Says which of the bundle's steps failed, ahead of what the code or the engine said.
    static auto name_the_step(activity::execution_result& result, std::string_view name) -> void {
      auto text = lua::cut_error_text(std::format("step {}: {}", name, result.error_message_));
      auto failure =
          capability::capability_failure{.code_ = result.error_class_, .message_ = text, .retryable_ = retryable(result)};
      result.error_json_    = capability::failure_json(failure);
      result.error_message_ = std::move(text);
    }

    static auto definition_of(runtime::state& s, std::string const& run_id) -> std::optional<store::workflow_definition> {
      auto run = s.workflows_->run(run_id);
      if (!run || !*run) {
        return std::nullopt;
      }
      auto definition = s.workflows_->definition((**run).definition_id_);
      if (!definition || !*definition) {
        return std::nullopt;
      }
      return std::move(**definition);
    }
  };

  static auto run_bundle_activity(runtime::state& s, activity::activity_context context)
      -> async::task<activity::execution_result> {
    return bundle_activity_handler::execute(s, std::move(context));
  }

  // All bundle activities of one process share this many attempts at once.
  static constexpr std::size_t bundle_activity_concurrency = 4;

  // One attempt of a call of a slot: the run's copy of the code, held to the slot's contracts.
  class slot_handler final {
  public:
    static auto execute(runtime::state& s, activity::activity_context context) -> async::task<activity::execution_result> {
      auto*      store  = store_executor(s);
      auto const run_id = context.claim_.activity_.run_id_;
      auto       name   = std::string{};
      auto       input  = std::optional<std::string>{};
      if (auto const call = json::document::parse(context.claim_.activity_.input_json_)) {
        if (auto const named = call->root().at_key("slot")) {
          name = std::string{named->get<std::string_view>().value_or("")};
        }
        if (auto const given = call->root().at_key("input")) {
          if (auto compact = json::minify(*given)) {
            input = std::move(*compact);
          }
        }
      }
      auto usable = co_await on_store(store, [&] { return s.workflows_->usable_slots(run_id); });
      if (!usable) {
        co_return failed("effect_log_unavailable", "the run's slots can't be read", true);
      }
      auto const slot = std::ranges::find(*usable, name, [](store::usable_slot const& one) { return one.code_.name_; });
      if (slot != usable->end() && slot->fault_) {
        co_return failed("slot_code_fault", std::format("the run's copy of slot {} is missing or changed", name), false);
      }
      if (slot == usable->end() || !input) {
        co_return failed("slot_unavailable",
                         std::format("the run has no code for slot {}, or its manifest doesn't name it", name.substr(0, 64)),
                         false);
      }
      if (!lua::serves_activity_surface(slot->code_.surface_)) {
        co_return failed("slot_unavailable", std::format("slot {}: this engine does not serve {}", name, slot->code_.surface_),
                         false);
      }
      if (auto broken = workflow::check_contract(slot->input_contract_json_, *input, workflow::contract_subject::argument)) {
        co_return code_failure("slot_input", std::format("slot {}: {}", name, *broken), "contract", false);
      }

      auto calls = co_await on_store(store, [&] { return calls_for(s, context.claim_, context.cancellation_, store); });
      if (!calls) {
        co_return failed("effect_log_unavailable", std::string(calls.error().message()), true);
      }
      // One file: no module, not even the host's.
      auto const offered =
          store::lua_activity_code{.surface_ = slot->code_.surface_, .source_ = slot->code_.source_, .modules_ = {}};
      auto const& activity_id = context.claim_.activity_.id_;
      auto        pinned = co_await on_store(store, [&] { return s.effects_->pin_lua_code(activity_id, offered, s.clock_()); });
      if (!pinned) {
        co_return failed("effect_log_unavailable",
                         std::format("the activity's code can't be pinned: {}", pinned.error().message()), true);
      }
      auto settings = co_await calls->settings();
      if (!settings) {
        co_return failed("effect_log_unavailable", "the run's effect settings can't be read", true);
      }

      std::call_once(s.slot_started_, [&s] {
        s.slot_home_    = std::make_unique<async::thread_executor>();
        s.slot_threads_ = std::make_unique<async::blocking_executor>(
            async::blocking_executor_config{.worker_count_ = slot_concurrency, .queue_capacity_ = slot_concurrency});
      });
      // The code reads what the call gave, not the slot's name around it.
      auto attempt                         = context;
      attempt.claim_.activity_.input_json_ = *input;
      auto result = co_await lua_handler::run_pinned(attempt, std::move(*pinned), lua::activity_limits{}, std::move(*calls),
                                                     std::move(settings), *s.slot_home_, *s.slot_threads_);
      if (result.status_ == activity::execution_status::succeeded) {
        if (auto broken = workflow::check_contract(slot->output_contract_json_, result.result_json_.value_or("null"),
                                                   workflow::contract_subject::output)) {
          co_return code_failure("slot_result", std::format("slot {}: {}", name, *broken), "contract", false);
        }
      } else if (result.status_ == activity::execution_status::failed && !result.park_) {
        // An error the code did not name is a fault of the code itself; a coded one keeps its code.
        if (result.error_class_ == "activity_error" || result.error_class_ == "invalid_activity_source") {
          co_return code_failure("slot_failed", std::format("slot {}: {}", name, result.error_message_), "error", false);
        }
        auto const* kind  = result.error_class_ == "resource_exhausted" ? "limit" : "error";
        auto const  again = retryable(result);
        co_return code_failure(result.error_class_, std::move(result.error_message_), kind, again);
      }
      co_return result;
    }
  };

  // A failure of a slot's code, naming its kind, which `workflow.try_slot` returns.
  static auto code_failure(std::string_view code, std::string message, std::string_view kind, bool retryable)
      -> activity::execution_result {
    auto         result = failed(code, lua::cut_error_text(message), retryable);
    json::writer out;
    out.begin_object();
    out.key("code").value(code);
    out.key("message").value(std::string_view{result.error_message_});
    out.key("retryable").value(retryable);
    out.key("kind").value(kind);
    out.end_object();
    if (auto written = out.finish()) {
      result.error_json_ = std::move(*written);
    }
    return result;
  }

  static auto retryable(activity::execution_result const& result) -> bool {
    auto parsed = json::document::parse(result.error_json_.value_or("{}"));
    if (!parsed) {
      return false;
    }
    auto const field = parsed->root().at_key("retryable");
    return field && field->get<bool>().value_or(false);
  }

  static auto run_slot(runtime::state& s, activity::activity_context context) -> async::task<activity::execution_result> {
    return slot_handler::execute(s, std::move(context));
  }

  // All slot calls of one process share this many attempts at once.
  static constexpr std::size_t slot_concurrency = 4;

  // Binds the registry's Lua activities to this runtime, and starts the threads they run on.
  static auto bind_lua_activities(runtime::state& s, extension::registry& extensions) -> void {
    auto const slots = extensions.lua_activity_slots();
    if (slots == 0U) {
      return;
    }
    // A thread for every attempt that may run at once, so a Lua attempt never waits for, or is refused, a thread.
    s.lua_home_    = std::make_unique<async::thread_executor>();
    s.lua_threads_ = std::make_unique<async::blocking_executor>(
        async::blocking_executor_config{.worker_count_ = slots, .queue_capacity_ = slots});
    auto* const state = std::addressof(s);
    extensions.bind_lua_activities(
        [state](std::string const&, extension::lua_activity_source const& source) -> extension::activity_factory {
          return [state, source] { return std::make_unique<lua_handler>(*state, source); };
        },
        *s.lua_home_);
  }

  static auto scheduler_parts(runtime::state& s) -> scheduler::parts {
    return scheduler::parts{
        .workflows_       = s.workflows_.get(),
        .activities_      = s.activities_.get(),
        .controls_        = s.controls_.get(),
        .interactions_    = s.interactions_.get(),
        .workflow_worker_ = s.workflow_worker_.get(),
        .activity_worker_ = s.activity_worker_.get(),
        .clock_           = s.clock_,
        .identifiers_     = s.identifiers_,
        .notifier_        = &s.notifier_,
        .after_recovery_ =
            [&s](store::activity_recovery recovered) { settle_recovered_activities(*s.activities_, s.identifiers_, recovered); },
    };
  }

  static auto run_scheduler(runtime::state& s) -> async::task<void> {
    auto result = co_await s.scheduler_->run(s.options_.scheduling_, [&s](scheduler::pass_report const& report) {
      // Between passes, on the scheduler's thread: the only thread that uses the connection while it runs.
      // Posted work runs first, so the readings below see what it did.
      auto const ran = run_jobs(s);
      record_idleness(s, report, ran);
      sample_gauges(s);
      auto ids = std::vector<std::string>{};
      {
        std::scoped_lock lock(s.watch_mutex_);
        for (auto const& [id, waiters] : s.watched_) {
          ids.push_back(id);
        }
      }
      auto taken = std::map<std::string, run_reading, std::less<>>{};
      for (auto const& id : ids) {
        auto reading =
            run_reading{.ordinal_ = report.ordinal_, .run_ = std::optional<store::workflow_run>{}, .blocked_reason_ = {}};
        if (auto run = s.workflows_->run(id); !run) {
          reading.run_ = std::unexpected(std::string(run.error().message()));
        } else {
          auto const& found = *run;
          if (found && report.idle() && !settled(found->status_)) {
            reading.blocked_reason_ = blocked_reason(s, *found);
          }
          reading.run_ = std::move(*run);
        }
        taken.insert_or_assign(id, std::move(reading));
      }
      {
        std::scoped_lock lock(s.watch_mutex_);
        s.latest_pass_ = report;
        for (auto& [id, reading] : taken) {
          if (s.watched_.contains(id)) {
            s.readings_.insert_or_assign(id, std::move(reading));
          }
        }
      }
      s.watch_cv_.notify_all();
    });
    if (!result) {
      // Said now, when it happens: `stop()` and a wait return it too, but only when a caller gets there.
      runtime_log.error(
          "scheduler stopped on an error: no run moves until it is started again",
          {{"error_code", scheduler::code_name(result.error().code())}, log::field::local("error", result.error().message())});
      {
        std::scoped_lock lock(s.outcome_mutex_);
        s.scheduler_failure_ = std::format("scheduler: {}", result.error().message());
      }
      s.scheduling_.store(false);
    }
    // Work posted before the loop stopped accepting it still runs, here, once: the loop has ended, so the connection
    // is free. From now on `post` runs work on its caller's thread.
    {
      std::scoped_lock lock(s.jobs_mutex_);
      s.jobs_accepted_ = false;
    }
    run_jobs(s);
    {
      std::scoped_lock lock(s.watch_mutex_);
      s.loop_ended_ = true;
    }
    s.watch_cv_.notify_all();
  }

  // Reads the backlog and exports it as gauges, on the scheduler's thread between passes: the one connection's user.
  // Gauges are sampled rather than counted up and down, so a restart, or two processes on one database, report what
  // the database holds.
  static auto sample_gauges(runtime::state& s) -> void {
    if (!telemetry::installed()) {
      return;
    }
    auto const now = std::chrono::steady_clock::now();
    if (now < s.next_gauge_sample_) {
      return;
    }
    s.next_gauge_sample_ = now + std::max(s.options_.gauge_interval_, std::chrono::milliseconds{1});
    auto const counts    = s.activities_->backlog();
    if (!counts) {
      runtime_log.warn("backlog not sampled", {{"error_code", store::code_name(counts.error().code())},
                                               log::field::local("error", counts.error().message())});
      return;
    }
    auto const at    = std::chrono::system_clock::now();
    auto const gauge = [&](std::string name, std::string unit, std::size_t value, telemetry::attributes attributes = {}) {
      telemetry::emit(telemetry::metric_point{.name_       = std::move(name),
                                              .unit_       = std::move(unit),
                                              .instrument_ = telemetry::instrument::gauge,
                                              .value_      = static_cast<double>(value),
                                              .attributes_ = std::move(attributes),
                                              .time_       = at});
    };
    auto const status = [](std::string_view value) {
      return telemetry::attributes{telemetry::attribute{.key_ = "status", .value_ = std::string{value}}};
    };
    gauge("engine.runs.active", "{run}", counts->runs_pending_, status("pending"));
    gauge("engine.runs.active", "{run}", counts->runs_running_, status("running"));
    gauge("engine.runs.active", "{run}", counts->runs_waiting_, status("waiting"));
    gauge("engine.runs.active", "{run}", counts->runs_suspended_, status("suspended"));
    gauge("engine.activities.pending", "{activity}", counts->activities_pending_);
    gauge("engine.activities.parked", "{activity}", counts->activities_parked_);
    gauge("engine.timers.armed", "{timer}", counts->timers_armed_);
  }

  // The idle check, on the scheduler's thread after a pass and the posted work it ran. A pass that moved
  // anything, or work run after it, makes the runtime busy until a later pass finds nothing to do.
  static auto record_idleness(runtime::state& s, scheduler::pass_report const& report, std::size_t jobs_ran) -> void {
    auto const quiet  = jobs_ran == 0U && report.idle() && report.timers_fired_ == 0U && report.admitted_ == 0U &&
                        report.leases_recovered_ == 0U && report.evaluations_recovered_ == 0U &&
                        report.interactions_expired_ == 0U;
    auto       reason = quiet ? busy_reason::none : busy_reason::active_work;
    if (reason == busy_reason::none) {
      auto const armed = s.activities_->armed_timers();
      if (!armed) {
        runtime_log.warn("armed timers not counted for the idle check", {{"error_code", store::code_name(armed.error().code())},
                                                                         log::field::local("error", armed.error().message())});
      }
      if (!armed || *armed != 0U) {
        reason = busy_reason::armed_timer;
      }
    }
    if (reason == busy_reason::none) {
      auto const blocked = s.activities_->waits_for_slot(s.activity_registry_.served(), s.resolvable_contracts_);
      if (!blocked) {
        runtime_log.warn("waits for slots not read for the idle check", {{"error_code", store::code_name(blocked.error().code())},
                                                                         log::field::local("error", blocked.error().message())});
      }
      if (!blocked || *blocked) {
        reason = busy_reason::active_work;
      }
    }
    std::scoped_lock lock(s.jobs_mutex_);
    // Work posted since `run_jobs` took the queue is not in this pass's report.
    if (!s.jobs_.empty()) {
      reason = busy_reason::active_work;
    }
    if (reason != busy_reason::none) {
      s.idleness_ = idle_state{.reason_ = reason, .since_ = std::nullopt};
    } else if (!s.idleness_.since_) {
      s.idleness_ = idle_state{.reason_ = busy_reason::none, .since_ = std::chrono::steady_clock::now()};
    }
  }

  // Runs the posted work queued so far, in the order it was posted.
  static auto run_jobs(runtime::state& s) -> std::size_t {
    auto taken = std::deque<std::function<void()>>{};
    {
      std::scoped_lock lock(s.jobs_mutex_);
      taken.swap(s.jobs_);
    }
    for (auto& job : taken) {
      job();
    }
    return taken.size();
  }

  // What an idle process's unsettled run waits on, in one line.
  static auto blocked_reason(runtime::state& s, store::workflow_run const& run) -> std::string {
    switch (run.status_) {
    case store::run_status::waiting_activity: {
      auto groups = s.activities_->pending_activities(s.activity_registry_.served(), s.resolvable_contracts_, run.id_);
      if (groups) {
        for (auto const& group : *groups) {
          if (!group.served_) {
            return std::format("it waits on activity type {} ({}{}), which no handler in this process serves",
                               group.activity_type_, store::activity_effect_name(group.effect_),
                               group.contract_id_ ? std::format(", contract {}", *group.contract_id_) : std::string{});
          }
        }
      }
      if (auto pools = s.pools_->list(s.clock_())) {
        for (auto const& pool : *pools) {
          if (std::ranges::any_of(pool.waiters_,
                                  [&](auto const& entry) { return entry.run_id_ == run.id_ && entry.waits_for_slot_; })) {
            return std::format("it waits for a slot of pool {}", pool.name_);
          }
        }
      }
      return "it waits on an activity that no handler in this process serves";
    }
    case store::run_status::waiting_retry:
      return "it waits for a retry timer that falls after the wait ends";
    case store::run_status::waiting_timer:
      return "it sleeps on a durable timer that fires after the wait ends";
    case store::run_status::waiting_signal:
      return "it waits for a signal (run signal) that hasn't been sent";
    case store::run_status::waiting_children: {
      // The run waits on its owned children, and each of those is blocked for a reason of its own.
      auto live = s.workflows_->live_children(run.id_);
      if (live && *live != 0U) {
        return std::format("it waits on {} owned child run(s), none of which this process can move (see run list)", *live);
      }
      return "it waits on a child group that nothing in this process resolves";
    }
    case store::run_status::suspended:
      return "it is suspended and needs a resume";
    case store::run_status::running:
      if (run.evaluation_owner_ && run.evaluation_lease_expires_at_) {
        return std::format("it is being evaluated by worker {} until {:%FT%TZ}", *run.evaluation_owner_,
                           std::chrono::floor<std::chrono::seconds>(*run.evaluation_lease_expires_at_));
      }
      return "another process is evaluating it";
    case store::run_status::pending:
      return run.control_intent_ ? "it is pending under a pause or cancel request" : "it is pending and was not admitted";
    case store::run_status::runnable: {
      auto definition = s.workflows_->definition(run.definition_id_);
      if (definition && *definition) {
        return std::format("it is runnable, but no evaluator in this process serves {}", (**definition).engine_version_);
      }
      return "it is runnable, but no evaluator in this process serves it";
    }
    default:
      return "nothing in this process can move it";
    }
  }
};
/// @endcond

runtime::runtime(std::unique_ptr<state> composed) : _state(std::move(composed)) {
}

runtime::~runtime() {
  if (_state) {
    static_cast<void>(stop());
    auto& s = *_state;
    s.workflows_->clear_event_hook();
    s.activities_->clear_event_hook();
    s.controls_->clear_event_hook();
    s.interactions_->clear_event_hook();
    s.notifier_.quiesce();
  }
}

runtime::runtime(runtime&& other) noexcept                    = default;
auto runtime::operator=(runtime&& other) noexcept -> runtime& = default;

auto runtime::open(runtime_options options) -> std::expected<runtime, error> {
  static constexpr std::string_view unrecorded_contract = "00000000-0000-0000-0000-000000000000";
  // Host modules: valid names, each once, kept sorted so every definition records them in one order.
  std::ranges::sort(options.lua_modules_, {}, &lua_module::name_);
  for (auto const& module : options.lua_modules_) {
    if (!valid_module_name(module.name_) || module.source_.empty()) {
      return std::unexpected(error(error_code::registration,
                                   std::format("host module '{}': a module needs a valid name and a source", module.name_)));
    }
  }
  if (auto const twice = std::ranges::adjacent_find(options.lua_modules_, {}, &lua_module::name_);
      twice != options.lua_modules_.end()) {
    return std::unexpected(error(error_code::registration, std::format("host module '{}' is registered twice", twice->name_)));
  }
  options.read_only_           = options.read_only_ || options.database_.read_only_;
  options.database_.read_only_ = options.read_only_;
  auto opened                  = store::database::open(options.database_);
  if (!opened) {
    return std::unexpected(error(error_code::open, std::string(opened.error().message())));
  }
  if (options.read_only_) {
    if (auto checked = store::check_schema(*opened); !checked) {
      if (checked.error().code() == store::error_code::schema_older) {
        return std::unexpected(error(error_code::schema_older, std::string(checked.error().message())));
      }
      return std::unexpected(error(error_code::open, std::format("migrate: {}", checked.error().message())));
    }
  } else if (auto migrated = store::migrate(*opened); !migrated) {
    // Another process's daemon serves the database: the message says how to go on, so it is passed as it is.
    if (migrated.error().code() == store::error_code::conflict) {
      return std::unexpected(error(error_code::conflict, std::string(migrated.error().message())));
    }
    return std::unexpected(error(error_code::open, std::format("migrate: {}", migrated.error().message())));
  }
  auto  composed = std::make_unique<state>(std::move(options), std::move(*opened));
  auto& s        = *composed;
  // The capabilities this runtime serves, one per name.
  for (auto const& implementation : s.options_.capabilities_) {
    if (auto added = s.capabilities_.add(implementation); !added) {
      return std::unexpected(error(error_code::registration, std::move(added.error())));
    }
  }
  auto hook = [notifier = &s.notifier_](std::string_view run_id, std::uint64_t sequence) { notifier->publish(run_id, sequence); };
  s.workflows_    = std::make_unique<store::workflow_repository>(s.database_, hook);
  s.activities_   = std::make_unique<store::activity_repository>(s.database_, hook);
  s.controls_     = std::make_unique<store::run_control_repository>(s.database_, hook);
  s.interactions_ = std::make_unique<store::interaction_repository>(s.database_, hook);
  s.bundles_      = std::make_unique<store::bundle_repository>(s.database_);
  s.pools_        = std::make_unique<store::pool_repository>(s.database_);
  if (s.options_.pools_ && !s.options_.read_only_) {
    if (auto set = s.pools_->configure(*s.options_.pools_, utc_now()); !set) {
      auto const code = set.error().code() == store::error_code::invalid_data ? error_code::invalid : error_code::store;
      return std::unexpected(error(code, std::format("pools: {}", set.error().message())));
    }
  }
  s.effects_ = std::make_unique<store::effect_repository>(s.database_);

  auto const register_lua = [&s](lua::host_api api, std::expected<workflow::evaluator, std::string> evaluator,
                                 bool default_surface = true) -> std::expected<void, error> {
    if (!evaluator) {
      return std::unexpected(error(error_code::registration, evaluator.error()));
    }
    auto registered = s.evaluators_.register_evaluator(workflow::evaluator_registration{
        .engine_version_ = std::string(lua::engine_version(api)), .handler_ = std::move(*evaluator)});
    if (!registered) {
      return std::unexpected(error(error_code::registration, std::string(registered.error().message())));
    }
    if (default_surface) {
      s.default_engine_version_ = std::string(lua::engine_version(api));
    }
    return {};
  };
  for (auto const api : {lua::host_api::completion_v0, lua::host_api::durable_v1, lua::host_api::durable_v2}) {
    if (auto registered = register_lua(api, lua::make_evaluator(api)); !registered) {
      return std::unexpected(std::move(registered.error()));
    }
  }

  // Consumer extensions: record each frozen contract before adapting it, adapt
  // the registry into the activity registry, register the contract-resolving host surfaces, and claim
  // only the contracts this process can resolve.
  std::optional<std::vector<std::string>>      resolvable_contracts;
  std::unordered_map<std::string, std::string> recorded_contract_ids;
  if (s.options_.extensions_) {
    internals::bind_lua_activities(s, *s.options_.extensions_);
    auto const& extensions   = *s.options_.extensions_;
    auto        contract_ids = s.options_.read_only_
                                   ? extension::find_contract_ids(extensions, *s.activities_)
                                   : extension::record_contract_ids(extensions, *s.activities_, s.identifiers_, utc_now());
    if (!contract_ids) {
      return std::unexpected(
          error(error_code::registration, std::format("record extension contracts: {}", contract_ids.error().message())));
    }
    // Read only, a contract nobody recorded is still served to checks, under an identifier that names no row: nothing
    // that could hold it is ever written.
    if (s.options_.read_only_) {
      for (auto const& identity : extensions.authorized_contracts()) {
        contract_ids->try_emplace(identity.qualified_name_, unrecorded_contract);
      }
    }
    resolvable_contracts.emplace();
    for (auto const& [qualified_name, contract_id] : *contract_ids) {
      auto adapted = extensions.adapt(qualified_name);
      if (!adapted) {
        return std::unexpected(
            error(error_code::registration, std::format("adapt extension {}: {}", qualified_name, adapted.error().message())));
      }
      if (auto registered = s.activity_registry_.register_activity(std::move(*adapted)); !registered) {
        return std::unexpected(error(error_code::registration,
                                     std::format("register extension {}: {}", qualified_name, registered.error().message())));
      }
      if (contract_id != unrecorded_contract) {
        resolvable_contracts->push_back(contract_id);
        s.resolvable_contracts_.push_back(contract_id);
      }
      s.contract_names_.push_back(qualified_name);
    }
    std::ranges::sort(s.contract_names_);
    recorded_contract_ids = *contract_ids;
    for (auto const api : {lua::host_api::durable_v3, lua::host_api::durable_v4}) {
      if (auto registered = register_lua(api, lua::make_evaluator(api, lua::make_contract_resolver(extensions, *contract_ids)));
          !registered) {
        return std::unexpected(std::move(registered.error()));
      }
    }
  }

  // `lua-5.5-v5` is served always. Without extensions its resolver registers nothing, so a v5 script
  // that schedules an activity is refused as v4's is. It isn't the default surface: a script picks it by name,
  // so a script written for the default keeps the surface it was written for.
  auto v5_resolver = s.options_.extensions_
                         ? lua::make_contract_resolver(*s.options_.extensions_, std::move(recorded_contract_ids))
                         : lua::contract_resolver{[](std::string_view) { return lua::contract_lookup{}; }};
  // `lua-5.5-v6` is v5 plus child workflows, with the same resolver. Like v5, a script picks it by name.
  auto v6_resolver = v5_resolver;
  // `lua-5.5-v7` is v6 plus per-call options and failures as values, with the same resolver.
  auto v7_resolver = v5_resolver;
  // `lua-5.5-v8` is v7 plus durable timers, with the same resolver.
  auto v8_resolver = v5_resolver;
  // `lua-5.5-v9` is v8 plus signals, with the same resolver.
  auto v9_resolver = v5_resolver;
  // `lua-5.5-v10` is v9 plus `require` of the definition's frozen modules, with the same resolver.
  auto v10_resolver = v5_resolver;
  // `lua-5.5-v11` is v10 plus narrowed child grants, with the same resolver.
  auto v11_resolver = v5_resolver;
  // `lua-5.5-v12` is v11 plus the `uses` of a call's options, with the same resolver.
  auto v12_resolver = v5_resolver;
  // `lua-5.5-v13` is v12 plus slots, with the same resolver.
  auto v13_resolver = v5_resolver;
  // `lua-5.5-v15` is v13 plus `hash`, with the same resolver.
  auto v15_resolver = v5_resolver;
  if (auto registered =
          register_lua(lua::host_api::durable_v5, lua::make_evaluator(lua::host_api::durable_v5, std::move(v5_resolver)), false);
      !registered) {
    return std::unexpected(std::move(registered.error()));
  }
  if (auto registered =
          register_lua(lua::host_api::durable_v6, lua::make_evaluator(lua::host_api::durable_v6, std::move(v6_resolver)), false);
      !registered) {
    return std::unexpected(std::move(registered.error()));
  }
  if (auto registered =
          register_lua(lua::host_api::durable_v7, lua::make_evaluator(lua::host_api::durable_v7, std::move(v7_resolver)), false);
      !registered) {
    return std::unexpected(std::move(registered.error()));
  }
  if (auto registered =
          register_lua(lua::host_api::durable_v8, lua::make_evaluator(lua::host_api::durable_v8, std::move(v8_resolver)), false);
      !registered) {
    return std::unexpected(std::move(registered.error()));
  }
  if (auto registered =
          register_lua(lua::host_api::durable_v9, lua::make_evaluator(lua::host_api::durable_v9, std::move(v9_resolver)), false);
      !registered) {
    return std::unexpected(std::move(registered.error()));
  }
  if (auto registered = register_lua(lua::host_api::durable_v10,
                                     lua::make_evaluator(lua::host_api::durable_v10, std::move(v10_resolver)), false);
      !registered) {
    return std::unexpected(std::move(registered.error()));
  }
  if (auto registered = register_lua(lua::host_api::durable_v11,
                                     lua::make_evaluator(lua::host_api::durable_v11, std::move(v11_resolver)), false);
      !registered) {
    return std::unexpected(std::move(registered.error()));
  }

  if (auto registered = register_lua(lua::host_api::durable_v12,
                                     lua::make_evaluator(lua::host_api::durable_v12, std::move(v12_resolver)), false);
      !registered) {
    return std::unexpected(std::move(registered.error()));
  }
  if (auto registered = register_lua(lua::host_api::durable_v13,
                                     lua::make_evaluator(lua::host_api::durable_v13, std::move(v13_resolver)), false);
      !registered) {
    return std::unexpected(std::move(registered.error()));
  }

  if (auto registered = register_lua(lua::host_api::durable_v15,
                                     lua::make_evaluator(lua::host_api::durable_v15, std::move(v15_resolver)), false);
      !registered) {
    return std::unexpected(std::move(registered.error()));
  }

  // The activity every call of a slot is: the code it runs is the calling run's own.
  if (auto registered = s.activity_registry_.register_activity(activity::activity_registration{
          .activity_type_ = "slot@1",
          .effect_        = store::activity_effect::idempotent,
          .handler_ = [state = std::addressof(s)](activity::activity_context context) -> async::task<activity::execution_result> {
            return internals::run_slot(*state, std::move(context));
          },
          .max_running_ = internals::slot_concurrency,
      });
      !registered) {
    return std::unexpected(error(error_code::registration, std::string(registered.error().message())));
  }

  // The activity every call of a bundle's own Lua activity is.
  if (auto registered = s.activity_registry_.register_activity(activity::activity_registration{
          .activity_type_ = "bundle_step@1",
          .effect_        = store::activity_effect::idempotent,
          .handler_ = [state = std::addressof(s)](activity::activity_context context) -> async::task<activity::execution_result> {
            return internals::run_bundle_activity(*state, std::move(context));
          },
          .max_running_ = internals::bundle_activity_concurrency,
      });
      !registered) {
    return std::unexpected(error(error_code::registration, std::string(registered.error().message())));
  }

  auto workflow_worker = workflow::workflow_worker::create(
      *s.workflows_, *s.activities_, s.evaluators_, s.clock_, s.identifiers_, s.interactions_.get(),
      workflow::workflow_worker_options{.worker_id_        = s.options_.worker_id_,
                                        .evaluation_lease_ = s.options_.evaluation_lease_,
                                        .child_resolver_ =
                                            make_child_resolver(*s.bundles_, *s.workflows_, s.options_.convert_command_)});
  if (!workflow_worker) {
    return std::unexpected(error(error_code::registration, std::string(workflow_worker.error().message())));
  }
  s.workflow_worker_   = std::make_unique<workflow::workflow_worker>(std::move(*workflow_worker));
  auto activity_worker = activity::activity_worker::create(
      *s.activities_, s.activity_registry_,
      activity::worker_config{
          .worker_id_          = s.options_.worker_id_,
          .lease_duration_     = s.options_.lease_duration_,
          .heartbeat_interval_ = s.options_.heartbeat_interval_,
          .resolvable_contracts_ =
              resolvable_contracts
                  ? std::function<std::vector<std::string>()>{[contracts = *resolvable_contracts] { return contracts; }}
                  : std::function<std::vector<std::string>()>{},
      },
      s.clock_, s.identifiers_);
  if (!activity_worker) {
    return std::unexpected(error(error_code::registration, std::string(activity_worker.error().message())));
  }
  s.activity_worker_ = std::make_unique<activity::activity_worker>(std::move(*activity_worker));
  return runtime(std::move(composed));
}

auto runtime::recover() -> std::expected<recovery_summary, error> {
  if (read_only()) {
    return std::unexpected(write_refused());
  }
  auto& s         = *_state;
  auto  recovered = recover_workflows(*s.workflows_, s.identifiers_, s.clock_);
  if (!recovered) {
    return std::unexpected(error(error_code::recovery, std::string(recovered.error().message())));
  }
  auto expired = s.activities_->recover_expired(utc_now());
  if (!expired) {
    return std::unexpected(error(error_code::recovery, std::string(expired.error().message())));
  }
  settle_recovered_activities(*s.activities_, s.identifiers_, *expired);
  if (auto fired = s.activities_->fire_due_timers(utc_now()); !fired) {
    return std::unexpected(error(error_code::recovery, std::string(fired.error().message())));
  }
  return *recovered;
}

auto runtime::start() -> std::expected<void, error> {
  if (read_only()) {
    return std::unexpected(write_refused());
  }
  auto& s = *_state;
  if (s.scope_) {
    if (s.scheduling_.load()) {
      return {};
    }
    std::scoped_lock lock(s.outcome_mutex_);
    return std::unexpected(
        error(error_code::execution, s.scheduler_failure_.value_or("the scheduler stopped on an error; stop it first")));
  }
  if (s.immediate_) {
    if (s.immediate_->in_flight() != 0U) {
      return std::unexpected(error(error_code::execution, "drain until nothing is in flight before starting the scheduler"));
    }
    s.immediate_.reset();
    s.manual_.reset();
    s.manual_epoch_.reset();
  }
  s.executor_    = std::make_unique<async::thread_executor>();
  auto scheduler = scheduler::scheduler::create(internals::scheduler_parts(s), *s.executor_);
  if (!scheduler) {
    return std::unexpected(error(error_code::execution, std::string(scheduler.error().message())));
  }
  s.scheduler_ = std::make_unique<scheduler::scheduler>(std::move(*scheduler));
  {
    std::scoped_lock lock(s.watch_mutex_);
    s.latest_pass_.reset();
    s.loop_ended_ = false;
  }
  {
    std::scoped_lock lock(s.jobs_mutex_);
    s.jobs_accepted_ = true;
    s.idleness_      = idle_state{};
  }
  s.scope_ = std::make_unique<async::task_scope>(*s.executor_);
  s.scheduling_.store(true);
  if (!s.scope_->spawn(internals::run_scheduler(s))) {
    s.scheduling_.store(false);
    std::scoped_lock lock(s.jobs_mutex_);
    s.jobs_accepted_ = false;
    return std::unexpected(error(error_code::execution, "the runtime scope refused the scheduler"));
  }
  return {};
}

auto runtime::stop() -> std::expected<void, error> {
  auto& s = *_state;
  s.immediate_.reset();
  s.manual_.reset();
  s.manual_epoch_.reset();
  if (!s.scope_) {
    return {};
  }
  s.scheduling_.store(false);
  s.scope_->request_stop();
  auto joined = s.scope_->join();
  s.scope_.reset();
  s.scheduler_.reset();
  s.executor_.reset();
  if (!joined.failures_.empty()) {
    return std::unexpected(error(error_code::shutdown, "the scheduler ended with an exception"));
  }
  std::scoped_lock lock(s.outcome_mutex_);
  if (s.scheduler_failure_) {
    return std::unexpected(error(error_code::shutdown, *s.scheduler_failure_));
  }
  return {};
}

auto runtime::post(std::function<void()> job) -> void {
  auto& s = *_state;
  {
    std::scoped_lock lock(s.jobs_mutex_);
    if (s.jobs_accepted_) {
      s.jobs_.push_back(std::move(job));
      s.idleness_ = idle_state{};
      // Under the lock: the loop can't end, and the scheduler can't go away, until it is released.
      s.scheduler_->wake();
      return;
    }
  }
  job();
}

auto runtime::idle() const -> idle_state {
  auto&            s = *_state;
  std::scoped_lock lock(s.jobs_mutex_);
  if (!s.jobs_accepted_) {
    return idle_state{};
  }
  return s.idleness_;
}

auto runtime::running() const noexcept -> bool {
  return _state && _state->scheduling_.load();
}

auto runtime::run_until_settled(std::string_view run_id, std::chrono::milliseconds timeout)
    -> std::expected<scheduler::wait_report, error> {
  if (read_only()) {
    return std::unexpected(write_refused());
  }
  auto&      s      = *_state;
  auto const report = [](scheduler::wait_outcome outcome, std::optional<store::workflow_run> run, std::string reason = {},
                         std::optional<scheduler::pass_report> const& pass = std::nullopt) {
    return scheduler::wait_report{
        .outcome_       = outcome,
        .run_           = std::move(run),
        .reason_        = std::move(reason),
        .next_deadline_ = pass ? pass->next_deadline_ : std::nullopt,
        .in_flight_     = pass ? pass->evaluations_in_flight_ + pass->activities_in_flight_ : 0U,
    };
  };
  auto const not_found = [&] { return error(error_code::not_found, std::format("workflow run {} does not exist", run_id)); };

  // The last reading of the run; before the scheduler's thread exists, the caller may take it itself.
  std::optional<store::workflow_run> last;
  bool const                         started_here = !running();
  if (started_here) {
    auto initial = s.workflows_->run(run_id);
    if (!initial) {
      return std::unexpected(error(error_code::store, std::string(initial.error().message())));
    }
    if (!*initial) {
      return std::unexpected(not_found());
    }
    if (settled((**initial).status_)) {
      return report(scheduler::wait_outcome::settled, std::move(**initial));
    }
    last = std::move(**initial);
  }

  // From here on the scheduler's thread reads the run after each pass.
  auto const id = std::string(run_id);
  {
    std::scoped_lock lock(s.watch_mutex_);
    ++s.watched_[id];
  }
  struct unwatch {
    runtime::state&    s_;
    std::string const& id_;
    bool               armed_{true};
    auto               done() -> void {
      if (!std::exchange(armed_, false)) {
        return;
      }
      std::scoped_lock lock(s_.watch_mutex_);
      if (auto found = s_.watched_.find(id_); found != s_.watched_.end() && --found->second == 0U) {
        s_.watched_.erase(found);
        s_.readings_.erase(id_);
      }
    }
    unwatch(runtime::state& s, std::string const& id) : s_(s), id_(id) {
    }
    unwatch(unwatch const&)                    = delete;
    auto operator=(unwatch const&) -> unwatch& = delete;
    ~unwatch() {
      done();
    }
  };
  unwatch watching(s, id);

  if (started_here) {
    if (auto started = start(); !started) {
      return std::unexpected(std::move(started.error()));
    }
  }
  auto const finish = [&](std::expected<scheduler::wait_report, error> result) -> std::expected<scheduler::wait_report, error> {
    watching.done();
    if (started_here) {
      if (auto stopped = stop(); !stopped && result) {
        return std::unexpected(std::move(stopped.error()));
      }
    }
    return result;
  };

  // Only a pass that began after this point is known to have seen the run as it is now.
  auto       seen       = s.scheduler_->passes_begun();
  auto const until      = std::chrono::steady_clock::now() + timeout;
  auto const until_wall = s.clock_() + timeout;
  s.scheduler_->wake();
  while (true) {
    std::optional<scheduler::pass_report> pass;
    std::optional<run_reading>            reading;
    bool                                  ended = false;
    {
      std::unique_lock lock(s.watch_mutex_);
      auto const       fresh = [&] {
        auto const found = s.readings_.find(id);
        return s.latest_pass_ && s.latest_pass_->ordinal_ > seen && found != s.readings_.end() &&
               found->second.ordinal_ == s.latest_pass_->ordinal_;
      };
      s.watch_cv_.wait_until(lock, until, [&] { return s.loop_ended_ || fresh(); });
      ended = s.loop_ended_;
      if (fresh()) {
        pass    = s.latest_pass_;
        reading = s.readings_.at(id);
      }
    }
    if (ended) {
      std::scoped_lock lock(s.outcome_mutex_);
      return finish(std::unexpected(error(error_code::execution, s.scheduler_failure_.value_or("the scheduler stopped"))));
    }
    if (!reading) {
      return finish(report(scheduler::wait_outcome::timed_out, std::move(last)));
    }
    if (!reading->run_) {
      return finish(std::unexpected(error(error_code::store, std::move(reading->run_.error()))));
    }
    if (!*reading->run_) {
      return finish(std::unexpected(not_found()));
    }
    last = std::move(**reading->run_);
    if (settled(last->status_)) {
      return finish(report(scheduler::wait_outcome::settled, std::move(last), {}, pass));
    }
    seen = pass->ordinal_;
    if (pass->idle() && (!pass->next_deadline_ || *pass->next_deadline_ > until_wall)) {
      return finish(report(scheduler::wait_outcome::blocked, std::move(last), std::move(reading->blocked_reason_), pass));
    }
  }
}

auto runtime::drain(std::function<store::timestamp()> clock) -> std::expected<scheduler::wait_report, error> {
  if (read_only()) {
    return std::unexpected(write_refused());
  }
  auto& s = *_state;
  if (s.scope_) {
    return std::unexpected(
        error(error_code::execution, "drain runs passes on the calling thread; stop the scheduler's thread first"));
  }
  if (!s.immediate_) {
    s.manual_    = std::make_unique<async::manual_executor>();
    auto created = scheduler::scheduler::create(internals::scheduler_parts(s), *s.manual_);
    if (!created) {
      s.manual_.reset();
      return std::unexpected(error(error_code::execution, std::string(created.error().message())));
    }
    s.immediate_ = std::make_unique<scheduler::scheduler>(std::move(*created));
  }
  struct lend_clock {
    state& s_;
    ~lend_clock() {
      s_.clock_override_ = {};
    }
  } const restore{s};
  s.clock_override_ = std::move(clock);
  if (s.clock_override_) {
    // Executor time follows the lent clock from the first drain that lent one.
    auto const now = s.clock_override_();
    if (!s.manual_epoch_) {
      s.manual_epoch_ = now;
    }
    auto const target = std::chrono::steady_clock::time_point{} +
                        std::chrono::duration_cast<std::chrono::steady_clock::duration>(now - *s.manual_epoch_);
    if (target > s.manual_->now()) {
      s.manual_->advance_to(target);
    }
  }
  scheduler::pass_report last;
  while (true) {
    auto pass = s.immediate_->pass(s.options_.scheduling_.limits_);
    if (!pass) {
      return std::unexpected(error(error_code::store, std::string(pass.error().message())));
    }
    last           = *pass;
    auto const ran = s.manual_->run_until_idle();
    if (s.immediate_->child_failed()) {
      return std::unexpected(error(error_code::execution, "an evaluation or activity child ended with an exception"));
    }
    if (pass->idle() && ran == 0U) { // idle() counts child-workflow progress too
      break;
    }
  }
  return scheduler::wait_report{
      .outcome_       = scheduler::wait_outcome::quiescent,
      .next_deadline_ = last.next_deadline_,
      .in_flight_     = s.immediate_->in_flight(),
  };
}

auto runtime::replay(std::string_view run_id, std::optional<std::string> source)
    -> std::expected<workflow::replay_report, error> {
  auto&                                                                  s = *_state;
  std::optional<std::expected<workflow::replay_report, workflow::error>> outcome;
  async::manual_executor                                                 executor;
  {
    async::task_scope scope(executor);
    auto              body = [&]() -> async::task<void> {
      outcome = co_await workflow::replay(*s.workflows_, *s.activities_, s.interactions_.get(), s.evaluators_, run_id,
                                          std::move(source));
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
  return _state->database_;
}

auto runtime::workflows() noexcept -> store::workflow_repository& {
  return *_state->workflows_;
}

auto runtime::activities() noexcept -> store::activity_repository& {
  return *_state->activities_;
}

auto runtime::controls() noexcept -> store::run_control_repository& {
  return *_state->controls_;
}

auto runtime::interactions() noexcept -> store::interaction_repository& {
  return *_state->interactions_;
}

auto runtime::bundles() noexcept -> store::bundle_repository& {
  return *_state->bundles_;
}

auto runtime::store_executor() noexcept -> async::executor* {
  return internals::store_executor(*_state);
}

auto runtime::pools() noexcept -> store::pool_repository& {
  return *_state->pools_;
}

auto runtime::lease_duration() const noexcept -> std::chrono::milliseconds {
  return _state->options_.lease_duration_;
}

auto runtime::effects() noexcept -> store::effect_repository& {
  return *_state->effects_;
}

auto runtime::attempt_calls_for(store::activity_claim const& claim, std::stop_token cancellation)
    -> std::expected<capability::attempt_calls, error> {
  return internals::calls_for(*_state, claim, std::move(cancellation), store_executor());
}

auto runtime::pending_activities(std::optional<std::string_view> run_id)
    -> std::expected<std::vector<store::pending_activity_group>, error> {
  auto& s      = *_state;
  auto  groups = s.activities_->pending_activities(s.activity_registry_.served(), s.resolvable_contracts_, run_id);
  if (!groups) {
    return std::unexpected(error(error_code::store, std::string(groups.error().message())));
  }
  return std::move(*groups);
}

auto runtime::contract_names() const -> std::span<std::string const> {
  return _state->contract_names_;
}

auto runtime::served() const -> served_activities {
  return served_activities{.activities_ = _state->activity_registry_.served(), .contracts_ = _state->resolvable_contracts_};
}

auto runtime::notifier() noexcept -> notify::run_notifier& {
  return _state->notifier_;
}

auto runtime::evaluators() noexcept -> workflow::evaluator_registry& {
  return _state->evaluators_;
}

auto runtime::new_identifier() -> std::string {
  return _state->uuids_();
}

auto runtime::signal(signal_send const& request) -> std::expected<store::signal_send_result, error> {
  if (read_only()) {
    return std::unexpected(write_refused());
  }
  auto const key = request.request_key_.empty() ? new_identifier() : request.request_key_;
  // The digest covers what the send is, so a key reused for another signal is a conflict.
  auto const digest = crypto::sha256_hex(std::format("signal\n{}\n{}\n{}\n{}", request.run_id_, request.lineage_ref_.value_or(""),
                                                     request.name_, request.payload_json_));
  auto       sent   = workflows().send_signal(store::signal_request{
      .lineage_ref_           = request.lineage_ref_,
      .run_id_                = request.run_id_,
      .name_                  = request.name_,
      .payload_json_          = request.payload_json_,
      .signal_id_             = new_identifier(),
      .event_id_              = new_identifier(),
      .correlation_id_        = request.run_id_,
      .sent_at_               = utc_now(),
      .request_               = store::request_identity{.scope_ = request.principal_, .key_ = key, .operation_digest_ = digest},
      .expected_run_sequence_ = request.expected_sequence_,
  });
  if (!sent) {
    auto const& failure = sent.error();
    auto const  code    = failure.code() == store::error_code::read_only       ? error_code::read_only
                          : failure.code() == store::error_code::invalid_state ? error_code::refused
                          : failure.code() == store::error_code::conflict      ? error_code::conflict
                          : failure.code() == store::error_code::not_found     ? error_code::not_found
                          : failure.code() == store::error_code::invalid_data  ? error_code::invalid
                                                                               : error_code::store;
    return std::unexpected(error(code, std::string(failure.message())));
  }
  return *sent;
}

auto runtime::default_engine_version() const -> std::string {
  return _state->default_engine_version_;
}

auto runtime::budget() const noexcept -> run_budget const& {
  return _state->options_.budget_;
}

auto runtime::lua_modules() const noexcept -> std::span<const lua_module> {
  return _state->options_.lua_modules_;
}

auto runtime::capabilities() const noexcept -> capability::registry const& {
  return _state->capabilities_;
}

auto runtime::read_only() const noexcept -> bool {
  return _state->options_.read_only_;
}

auto runtime::convert_command() const -> std::string_view {
  return _state->options_.convert_command_;
}

auto runtime::admit_grants(std::string_view principal, std::span<const store::capability_grant> grants) const
    -> std::expected<void, error> {
  if (!_state->options_.grant_policy_) {
    return {};
  }
  if (auto allowed = _state->options_.grant_policy_(principal, grants); !allowed) {
    return std::unexpected(error(error_code::refused, std::format("grant_refused\n{}", allowed.error())));
  }
  return {};
}

auto runtime::checks_starts() const -> bool {
  return static_cast<bool>(_state->options_.start_check_);
}

auto runtime::runs_bundle_activities() const -> bool {
  return _state->options_.runs_bundle_activities_;
}

auto runtime::accepts_slot_code() const -> bool {
  return _state->options_.accepts_slot_code_;
}

auto runtime::check_start(start_subject const& subject) const -> std::expected<std::optional<start_question>, error> {
  if (!_state->options_.start_check_) {
    return std::optional<start_question>{};
  }
  auto asked = _state->options_.start_check_(subject);
  if (!asked) {
    return std::unexpected(error(error_code::refused, std::format("grant_refused\n{}", asked.error())));
  }
  return std::move(*asked);
}

} // namespace centurion::engine::runtime
