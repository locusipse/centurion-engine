// Verifies the run lifecycle's telemetry end to end: a run's `run`, `evaluation` and `activity.attempt` spans
// and its metrics are emitted once, when the event that closes each step commits, keyed by (run, sequence); a run
// continued in a new process after a restart emits no step twice, and a replay emits nothing.
#include <catch2/catch_test_macros.hpp>
#include <sqlite3.h>

import centurion.engine.activity;
import centurion.engine.async;
import centurion.engine.extension;
import centurion.engine.log;
import centurion.engine.runtime;
import centurion.engine.scheduler;
import centurion.engine.store;
import centurion.engine.telemetry;
import std;

namespace {

namespace rt        = centurion::engine::runtime;
namespace st        = centurion::engine::store;
namespace ext       = centurion::engine::extension;
namespace act       = centurion::engine::activity;
namespace telemetry = centurion::engine::telemetry;

// Keeps everything a pipeline sends it.
struct recorded {
  std::mutex                           mutex_;
  std::vector<telemetry::span>         spans_;
  std::vector<telemetry::metric_point> metrics_;
  std::vector<telemetry::log_record>   logs_;
};

class recording_exporter final : public telemetry::exporter {
  std::shared_ptr<recorded> _into;

public:
  explicit recording_exporter(std::shared_ptr<recorded> into) : _into(std::move(into)) {
  }
  auto export_spans(std::span<telemetry::span const> batch, std::chrono::steady_clock::time_point /*deadline*/) -> bool override {
    std::scoped_lock const lock{_into->mutex_};
    _into->spans_.insert(_into->spans_.end(), batch.begin(), batch.end());
    return true;
  }
  auto export_metrics(std::span<telemetry::metric_point const> batch, std::chrono::steady_clock::time_point /*deadline*/)
      -> bool override {
    std::scoped_lock const lock{_into->mutex_};
    _into->metrics_.insert(_into->metrics_.end(), batch.begin(), batch.end());
    return true;
  }
  auto export_logs(std::span<telemetry::log_record const> batch, std::chrono::steady_clock::time_point /*deadline*/)
      -> bool override {
    std::scoped_lock const lock{_into->mutex_};
    _into->logs_.insert(_into->logs_.end(), batch.begin(), batch.end());
    return true;
  }
};

// Installs a recording pipeline for one test and removes it after.
class installed_recorder {
  std::shared_ptr<recorded>            _recorded = std::make_shared<recorded>();
  std::shared_ptr<telemetry::pipeline> _pipeline =
      std::make_shared<telemetry::pipeline>(std::make_unique<recording_exporter>(_recorded));

public:
  installed_recorder() {
    telemetry::install(_pipeline);
  }
  ~installed_recorder() {
    telemetry::install({});
    _pipeline->shutdown();
  }
  installed_recorder(installed_recorder const&)                    = delete;
  auto operator=(installed_recorder const&) -> installed_recorder& = delete;

  // Everything emitted so far, once the pipeline has sent it.
  auto spans() -> std::vector<telemetry::span> {
    REQUIRE(_pipeline->flush(std::chrono::seconds{5}));
    std::scoped_lock const lock{_recorded->mutex_};
    return _recorded->spans_;
  }
  auto metrics() -> std::vector<telemetry::metric_point> {
    REQUIRE(_pipeline->flush(std::chrono::seconds{5}));
    std::scoped_lock const lock{_recorded->mutex_};
    return _recorded->metrics_;
  }
  auto logs() -> std::vector<telemetry::log_record> {
    REQUIRE(_pipeline->flush(std::chrono::seconds{5}));
    std::scoped_lock const lock{_recorded->mutex_};
    return _recorded->logs_;
  }
};

// Fails as many first attempts as its input's `fail` says, with a retryable error, then echoes the attempt number.
class flaky final : public ext::activity_handler {
public:
  auto execute(centurion::engine::async::task_scope& /*owned_work*/, act::activity_context context)
      -> centurion::engine::async::task<act::execution_result> override {
    auto const& activity = context.claim_.activity_;
    // `"fail":N` in the input: the first N attempts fail.
    auto const at   = activity.input_json_.find(R"("fail":)");
    auto const fail = at == std::string::npos ? 0 : activity.input_json_[at + 7] - '0';
    if (std::cmp_less_equal(activity.attempt_count_, fail)) {
      co_return act::execution_result{.status_        = act::execution_status::failed,
                                      .result_json_   = std::nullopt,
                                      .error_class_   = "busy",
                                      .error_message_ = "not yet",
                                      .error_json_    = R"({"code":"busy","message":"not yet","retryable":true})",
                                      .retry_after_   = std::nullopt};
    }
    co_return act::execution_result{.status_        = act::execution_status::succeeded,
                                    .result_json_   = std::format(R"({{"attempt":{}}})", activity.attempt_count_),
                                    .error_class_   = {},
                                    .error_message_ = {},
                                    .error_json_    = std::nullopt,
                                    .retry_after_   = std::nullopt};
  }
};

// What a lingering attempt and the test tell each other.
struct linger_gate {
  std::atomic<int>  started_{0};
  std::atomic<bool> release_{false};
};

// Holds its attempt, renewing nothing itself, until the test releases it or the run's cancellation is requested.
class linger final : public ext::activity_handler {
  std::shared_ptr<linger_gate> _gate;

public:
  explicit linger(std::shared_ptr<linger_gate> gate) : _gate(std::move(gate)) {
  }
  auto execute(centurion::engine::async::task_scope& /*owned_work*/, act::activity_context context)
      -> centurion::engine::async::task<act::execution_result> override {
    _gate->started_.fetch_add(1);
    while (!_gate->release_.load() && !context.cancellation_.stop_requested()) {
      co_await centurion::engine::async::sleep_for(std::chrono::milliseconds{10});
    }
    co_return act::execution_result{.status_        = act::execution_status::succeeded,
                                    .result_json_   = R"({"lingered":true})",
                                    .error_class_   = {},
                                    .error_message_ = {},
                                    .error_json_    = std::nullopt,
                                    .retry_after_   = std::nullopt};
  }
};

struct host_parts {
  centurion::engine::async::thread_executor executor_;
  std::shared_ptr<ext::registry>            registry_ = std::make_shared<ext::registry>();
  std::shared_ptr<linger_gate>              gate_     = std::make_shared<linger_gate>();

  host_parts() {
    REQUIRE(registry_
                ->register_extension(
                    ext::activity_descriptor{.namespace_               = "test",
                                             .name_                    = "flaky",
                                             .contract_version_        = 1,
                                             .input_schema_digest_     = std::string(64, '0'),
                                             .result_schema_digest_    = std::string(64, '0'),
                                             .result_nullable_         = false,
                                             .effect_                  = st::activity_effect::idempotent,
                                             .required_capabilities_   = {},
                                             .max_concurrent_attempts_ = 4},
                    [] { return std::make_unique<flaky>(); }, executor_)
                .has_value());
    REQUIRE(registry_->authorize("test.flaky@1", {}).has_value());
    REQUIRE(registry_
                ->register_extension(
                    ext::activity_descriptor{.namespace_               = "test",
                                             .name_                    = "linger",
                                             .contract_version_        = 1,
                                             .input_schema_digest_     = std::string(64, '0'),
                                             .result_schema_digest_    = std::string(64, '0'),
                                             .result_nullable_         = false,
                                             .effect_                  = st::activity_effect::idempotent,
                                             .required_capabilities_   = {},
                                             .max_concurrent_attempts_ = 4},
                    [gate = gate_] { return std::make_unique<linger>(gate); }, executor_)
                .has_value());
    REQUIRE(registry_->authorize("test.linger@1", {}).has_value());
  }

  // A host whose attempts' leases are short, so a renewal comes soon.
  auto open_short_leases(std::filesystem::path path) -> rt::runtime {
    auto host = rt::runtime::open(rt::runtime_options{.database_           = st::options{.path_ = std::move(path)},
                                                      .extensions_         = registry_,
                                                      .lease_duration_     = std::chrono::seconds{20},
                                                      .heartbeat_interval_ = std::chrono::milliseconds{50}});
    REQUIRE(host.has_value());
    return std::move(*host);
  }

  auto open(std::filesystem::path path) -> rt::runtime {
    auto host =
        rt::runtime::open(rt::runtime_options{.database_ = st::options{.path_ = std::move(path)}, .extensions_ = registry_});
    REQUIRE(host.has_value());
    return std::move(*host);
  }
};

auto start(rt::runtime& host, std::string source) -> std::string {
  auto const started = rt::start_script_run(host, rt::script_start{.source_         = std::move(source),
                                                                   .name_           = "observed",
                                                                   .engine_version_ = "lua-5.5-v9",
                                                                   .input_json_     = R"({"secret":"planted-run-input"})",
                                                                   .principal_      = "local"});
  REQUIRE(started.has_value());
  return started->id_;
}

auto named(std::vector<telemetry::span> const& spans, std::string_view name) -> std::vector<telemetry::span> {
  auto out = std::vector<telemetry::span>{};
  std::ranges::copy_if(spans, std::back_inserter(out), [name](auto const& item) { return item.name_ == name; });
  return out;
}

auto text_attribute(telemetry::span const& item, std::string_view key) -> std::optional<std::string> {
  for (auto const& attribute : item.attributes_) {
    if (attribute.key_ == key) {
      if (auto const* value = std::get_if<std::string>(&attribute.value_)) {
        return *value;
      }
    }
  }
  return std::nullopt;
}

auto integer_attribute(telemetry::span const& item, std::string_view key) -> std::optional<std::int64_t> {
  for (auto const& attribute : item.attributes_) {
    if (attribute.key_ == key) {
      if (auto const* value = std::get_if<std::int64_t>(&attribute.value_)) {
        return *value;
      }
    }
  }
  return std::nullopt;
}

auto bool_attribute(telemetry::span const& item, std::string_view key) -> std::optional<bool> {
  for (auto const& attribute : item.attributes_) {
    if (attribute.key_ == key) {
      if (auto const* value = std::get_if<bool>(&attribute.value_)) {
        return *value;
      }
    }
  }
  return std::nullopt;
}

auto has_key(telemetry::attributes const& attributes, std::string_view key) -> bool {
  return std::ranges::any_of(attributes, [key](auto const& attribute) { return attribute.key_ == key; });
}

auto log_text(telemetry::log_record const& record, std::string_view key) -> std::optional<std::string> {
  for (auto const& attribute : record.attributes_) {
    if (attribute.key_ == key) {
      if (auto const* value = std::get_if<std::string>(&attribute.value_)) {
        return *value;
      }
    }
  }
  return std::nullopt;
}

auto mentions(telemetry::attributes const& attributes, std::string_view needle) -> bool {
  return std::ranges::any_of(attributes, [needle](auto const& attribute) {
    auto const* value = std::get_if<std::string>(&attribute.value_);
    return value != nullptr && value->contains(needle);
  });
}

// The sequence of each event of @p type in the run's history.
auto sequences_of(rt::runtime& host, std::string_view run_id, std::string_view type) -> std::vector<std::uint64_t> {
  auto const history = host.workflows().events(run_id);
  REQUIRE(history.has_value());
  auto out = std::vector<std::uint64_t>{};
  for (auto const& event : *history) {
    if (event.event_type_ == type) {
      out.push_back(event.sequence_);
    }
  }
  return out;
}

constexpr auto activity_then_signal = R"lua(
local fetched = workflow.activity("fetch", "test.flaky@1", '{"fail":1,"secret":"planted-activity-input"}',
  { retry = { max_attempts = 2, initial_ms = 10, jitter = false } })
local go = workflow.receive("go", "go")
workflow.complete(fetched)
)lua";

// Runs the script to its wait for the signal "go", sends it, and waits for the run to end.
auto run_through_signal(installed_recorder& /*recorder*/, host_parts& parts, rt::runtime& host, std::string source)
    -> std::string {
  static_cast<void>(parts);
  auto const run_id  = start(host, std::move(source));
  auto const blocked = host.run_until_settled(run_id, std::chrono::seconds{20});
  REQUIRE(blocked.has_value());
  REQUIRE(
      host.signal(rt::signal_send{.run_id_ = run_id, .name_ = "go", .payload_json_ = "{}", .principal_ = "local"}).has_value());
  auto const settled = host.run_until_settled(run_id, std::chrono::seconds{20});
  REQUIRE(settled.has_value());
  return run_id;
}

// The engine never learns the concepts of a model, a prompt, a token or a tool: no signal's name, attribute key or log
// message uses those words.
auto engine_boundary_holds(installed_recorder& recorder) -> bool {
  constexpr std::array words{std::string_view{"model"}, std::string_view{"prompt"}, std::string_view{"token"},
                             std::string_view{"tool"}};
  auto const           clean = [&](std::string_view name) {
    return std::ranges::none_of(words, [&](std::string_view word) { return name.contains(word); });
  };
  auto const keys_clean = [&](telemetry::attributes const& attributes) {
    return std::ranges::all_of(attributes, [&](auto const& attribute) { return clean(attribute.key_); });
  };
  auto ok = true;
  for (auto const& item : recorder.spans()) {
    ok = ok && clean(item.name_) && keys_clean(item.attributes_) && std::ranges::all_of(item.events_, [&](auto const& event) {
           return clean(event.name_) && keys_clean(event.attributes_);
         });
  }
  for (auto const& point : recorder.metrics()) {
    ok = ok && clean(point.name_) && keys_clean(point.attributes_);
  }
  for (auto const& record : recorder.logs()) {
    ok = ok && clean(record.body_) && keys_clean(record.attributes_);
  }
  return ok;
}

auto counted_metric(std::vector<telemetry::metric_point> const& metrics, std::string_view name, std::string_view label,
                    std::string_view value) -> std::ptrdiff_t {
  return std::ranges::count_if(metrics, [&](auto const& point) {
    return point.name_ == name && std::ranges::any_of(point.attributes_, [&](auto const& attribute) {
             auto const* held = std::get_if<std::string>(&attribute.value_);
             return attribute.key_ == label && held != nullptr && *held == value;
           });
  });
}

auto log_with_body(std::vector<telemetry::log_record> const& logs, std::string_view body)
    -> std::optional<telemetry::log_record> {
  for (auto const& record : logs) {
    if (record.body_ == body) {
      return record;
    }
  }
  return std::nullopt;
}

// Polls @p done until it holds, for at most 60 seconds; a slow machine is waited for, a missing signal fails after.
template <typename Done> auto eventually(Done done) -> void {
  auto const limit = std::chrono::steady_clock::now() + std::chrono::seconds{60};
  while (!done() && std::chrono::steady_clock::now() < limit) {
    std::this_thread::sleep_for(std::chrono::milliseconds{10});
  }
  REQUIRE(done());
}

// Runs @p sql on a connection of its own to the database file at @p path, as another process would.
auto execute_elsewhere(std::filesystem::path const& path, std::string const& sql) -> void {
  sqlite3* raw = nullptr;
  REQUIRE(sqlite3_open(path.string().c_str(), &raw) == SQLITE_OK);
  sqlite3_busy_timeout(raw, 5000);
  char* message = nullptr;
  auto  code    = sqlite3_exec(raw, sql.c_str(), nullptr, nullptr, &message);
  INFO((message != nullptr ? message : ""));
  sqlite3_free(message);
  sqlite3_close(raw);
  REQUIRE(code == SQLITE_OK);
}

// The sum of the counter's points that carry @p label equal to @p value.
auto counted_sum(std::vector<telemetry::metric_point> const& metrics, std::string_view name, std::string_view label,
                 std::string_view value) -> double {
  auto sum = 0.0;
  for (auto const& point : metrics) {
    if (point.name_ != name) {
      continue;
    }
    for (auto const& attribute : point.attributes_) {
      auto const* held = std::get_if<std::string>(&attribute.value_);
      if (attribute.key_ == label && held != nullptr && *held == value) {
        sum += point.value_;
      }
    }
  }
  return sum;
}

auto scratch_directory(std::string_view stem) -> std::filesystem::path {
  auto const directory = std::filesystem::temp_directory_path() /
                         std::format("centurion-engine-{}-{}", stem, std::chrono::steady_clock::now().time_since_epoch().count());
  std::filesystem::create_directories(directory);
  return directory;
}

} // namespace

TEST_CASE("a run emits its run, evaluation and attempt spans and its metrics once each step commits", "[runtime][telemetry]") {
  installed_recorder recorder;
  host_parts         parts;
  auto               host    = parts.open(":memory:");
  auto const         run_id  = start(host, R"lua(
return workflow.complete(workflow.activity("fetch", "test.flaky@1", '{"fail":1,"secret":"planted-activity-input"}',
  { retry = { max_attempts = 2, initial_ms = 10, jitter = false } })))lua");
  auto const         settled = host.run_until_settled(run_id, std::chrono::seconds{20});
  REQUIRE(settled.has_value());
  REQUIRE(settled->run_.has_value());
  REQUIRE(settled->run_->status_ == st::run_status::completed);

  auto const spans     = recorder.spans();
  auto const trace     = telemetry::trace_id_of(run_id);
  auto const run_spans = named(spans, "run");
  REQUIRE(run_spans.size() == 1U);
  auto const& root = run_spans.front();
  CHECK(root.trace_id_ == trace);
  CHECK(root.span_id_ == telemetry::span_id_of(run_id, 0));
  CHECK_FALSE(root.parent_span_id_.has_value());
  CHECK(root.status_ == telemetry::span_status::ok);
  CHECK(text_attribute(root, "outcome") == "workflow.completed");
  CHECK(text_attribute(root, "definition").has_value()); // a script run's generated definition name

  // One evaluation per dispatch, each closed by the event after it, a child of the run's span.
  auto const evaluations = named(spans, "evaluation");
  auto const dispatches  = sequences_of(host, run_id, "workflow.running");
  REQUIRE(evaluations.size() == dispatches.size());
  for (auto const& evaluation : evaluations) {
    CHECK(evaluation.trace_id_ == trace);
    CHECK(evaluation.parent_span_id_ == root.span_id_);
  }
  // The last evaluation completes the run: its span is keyed by the completion's sequence.
  auto const completed = sequences_of(host, run_id, "workflow.completed");
  REQUIRE(completed.size() == 1U);
  CHECK(std::ranges::any_of(evaluations, [&](auto const& evaluation) {
    return evaluation.span_id_ == telemetry::span_id_of(run_id, completed.front()) &&
           text_attribute(evaluation, "outcome") == "workflow.completed";
  }));

  // Two attempts: the first failed and was retried, the second completed; each span's id is derived from its attempt's
  // id, so a consumer can name it as a parent while the attempt runs.
  auto const attempts = named(spans, "activity.attempt");
  REQUIRE(attempts.size() == 2U);
  CHECK(attempts[0].status_ == telemetry::span_status::error);
  CHECK(attempts[1].status_ == telemetry::span_status::ok);
  for (auto const& attempt : attempts) {
    CHECK(attempt.parent_span_id_ == root.span_id_);
    CHECK(text_attribute(attempt, "contract") == "test.flaky@1");
    auto const attempt_id = text_attribute(attempt, "attempt_id");
    REQUIRE(attempt_id.has_value());
    CHECK(attempt.span_id_ == telemetry::span_id_of(*attempt_id, 0));
  }
  // The retried attempt says why it failed, that it is not final and when the next one is due; the last says nothing.
  CHECK(text_attribute(attempts[0], "error_code") == "busy");
  CHECK(bool_attribute(attempts[0], "final") == false);
  CHECK(integer_attribute(attempts[0], "retry_in_ms").has_value());
  CHECK_FALSE(text_attribute(attempts[1], "error_code").has_value());
  CHECK_FALSE(bool_attribute(attempts[1], "final").has_value());
  CHECK_FALSE(integer_attribute(attempts[1], "retry_in_ms").has_value());
  CHECK(integer_attribute(root, "children") == 0);
  CHECK_FALSE(text_attribute(root, "error_code").has_value());

  // Attributes carry ids, names and outcomes, never the run's or the activity's input.
  for (auto const& item : spans) {
    CHECK_FALSE(mentions(item.attributes_, "planted"));
  }

  auto const metrics = recorder.metrics();
  auto const has     = [&](std::string_view name) {
    return std::ranges::any_of(metrics, [name](auto const& point) { return point.name_ == name; });
  };
  CHECK(has("engine.run.pickup_delay"));
  CHECK(has("engine.evaluation.duration"));
  CHECK(has("engine.evaluation.events_replayed"));
  CHECK(has("engine.activity.duration"));
  CHECK(has("engine.store.transaction.duration"));
  CHECK(has("engine.store.busy_wait"));
  CHECK(has("engine.run.duration"));
  CHECK(has("engine.activity.pickup_delay"));
  for (auto const& point : metrics) {
    CHECK_FALSE(mentions(point.attributes_, "planted"));
    // No metric names a run or an attempt: that would be a series per run.
    CHECK_FALSE(has_key(point.attributes_, "run_id"));
    CHECK_FALSE(has_key(point.attributes_, "attempt_id"));
  }
  auto const counted = [&](std::string_view name, std::string_view label, std::string_view value) {
    return std::ranges::count_if(metrics, [&](auto const& point) {
      return point.name_ == name && point.instrument_ == telemetry::instrument::counter &&
             std::ranges::any_of(point.attributes_, [&](auto const& attribute) {
               auto const* held = std::get_if<std::string>(&attribute.value_);
               return attribute.key_ == label && held != nullptr && *held == value;
             });
    });
  };
  CHECK(counted("engine.run.completed", "outcome", "completed") == 1);
  CHECK(counted("engine.activity.retries", "error_code", "busy") == 1);

  // The run's own records: a start, an end that says how it ended, and the failed attempt, with the ids that tie them
  // to the run's span, and none of the run's or the activity's input.
  auto const logs      = recorder.logs();
  auto const log_named = [&](std::string_view body) -> std::optional<telemetry::log_record> {
    for (auto const& record : logs) {
      if (record.body_ == body) {
        return record;
      }
    }
    return std::nullopt;
  };
  auto const started = log_named("run started");
  auto const ended   = log_named("run ended");
  auto const failed  = log_named("activity attempt failed");
  REQUIRE(started.has_value());
  REQUIRE(ended.has_value());
  REQUIRE(failed.has_value());
  CHECK(started->severity_ == telemetry::severity::info);
  CHECK(ended->severity_ == telemetry::severity::info);
  CHECK(log_text(*ended, "component") == "engine.run");
  CHECK(log_text(*ended, "run_id") == run_id);
  CHECK(log_text(*ended, "outcome") == "completed");
  CHECK(started->trace_id_ == telemetry::trace_id_of(run_id));
  CHECK(started->span_id_ == root.span_id_);
  CHECK(failed->severity_ == telemetry::severity::warn); // a retry follows
  CHECK(log_text(*failed, "error_code") == "busy");
  CHECK(log_text(*failed, "contract") == "test.flaky@1");
  for (auto const& record : logs) {
    CHECK_FALSE(mentions(record.attributes_, "planted"));
    CHECK_FALSE(record.body_.contains("planted"));
  }
}

TEST_CASE("a run continued after a restart emits each step's span once, keyed by (run, sequence), and a replay emits "
          "nothing",
          "[runtime][telemetry][restart]") {
  auto const directory =
      std::filesystem::temp_directory_path() /
      std::format("centurion-engine-telemetry-{}", std::chrono::steady_clock::now().time_since_epoch().count());
  std::filesystem::create_directories(directory);
  auto const path = directory / "engine.db";

  installed_recorder recorder;
  host_parts         parts;
  auto               run_id = std::string{};
  {
    // The first process runs the activity, then the run waits for its signal and the process ends.
    auto host = parts.open(path);
    REQUIRE(host.recover().has_value());
    run_id             = start(host, activity_then_signal);
    auto const blocked = host.run_until_settled(run_id, std::chrono::seconds{20});
    REQUIRE(blocked.has_value());
    CHECK(blocked->outcome_ == centurion::engine::scheduler::wait_outcome::blocked);
  }
  auto const before_restart = recorder.spans();
  CHECK(named(before_restart, "run").empty());
  CHECK(named(before_restart, "activity.attempt").size() == 2U);

  // A new process opens the same file, recovers, and the run finishes there.
  auto host = parts.open(path);
  REQUIRE(host.recover().has_value());
  REQUIRE(
      host.signal(rt::signal_send{.run_id_ = run_id, .name_ = "go", .payload_json_ = "{}", .principal_ = "local"}).has_value());
  auto const settled = host.run_until_settled(run_id, std::chrono::seconds{20});
  REQUIRE(settled.has_value());
  REQUIRE(settled->run_.has_value());
  REQUIRE(settled->run_->status_ == st::run_status::completed);

  auto const spans = recorder.spans();
  // Every span once: no id repeats across the two processes.
  auto ids = std::set<telemetry::span_id>{};
  for (auto const& item : spans) {
    CHECK(ids.insert(item.span_id_).second);
  }
  CHECK(named(spans, "run").size() == 1U);
  CHECK(named(spans, "activity.attempt").size() == 2U);
  CHECK(named(spans, "evaluation").size() == sequences_of(host, run_id, "workflow.running").size());

  // Each step span's id is the one its closing event names, and an attempt's the one its attempt names, so a restart
  // cannot give a step a second span.
  auto const history = host.workflows().events(run_id);
  REQUIRE(history.has_value());
  for (auto const& item : spans) {
    if (item.name_ == "run") {
      continue;
    }
    if (item.name_ == "activity.attempt") {
      auto const attempt_id = text_attribute(item, "attempt_id");
      REQUIRE(attempt_id.has_value());
      CHECK(item.span_id_ == telemetry::span_id_of(*attempt_id, 0));
      continue;
    }
    CHECK(std::ranges::any_of(*history, [&](st::workflow_event const& event) {
      return telemetry::span_id_of(run_id, event.sequence_) == item.span_id_;
    }));
  }

  // Replaying the finished run evaluates its whole history again and emits nothing.
  auto const replayed = host.replay(run_id);
  REQUIRE(replayed.has_value());
  CHECK(recorder.spans().size() == spans.size());

  std::error_code ignored;
  std::filesystem::remove_all(directory, ignored);
}

TEST_CASE("an engine log record about a run names its component and run, and carries the run's span",
          "[runtime][telemetry][log]") {
  namespace logging = centurion::engine::log;
  struct kept {
    std::string                           component_;
    std::string                           message_;
    std::optional<std::string>            run_id_;
    std::optional<logging::trace_context> trace_;
  };
  auto records = std::make_shared<std::pair<std::mutex, std::vector<kept>>>();
  logging::set_sink([records](logging::record const& entry) {
    auto item = kept{.component_ = std::string{entry.component_},
                     .message_   = std::string{entry.message_},
                     .run_id_    = std::nullopt,
                     .trace_     = entry.trace_};
    for (auto const& field : entry.fields_) {
      if (auto const* text = std::get_if<std::string_view>(&field.value_); text != nullptr && field.key_ == "run_id") {
        item.run_id_ = std::string{*text};
      }
    }
    std::scoped_lock const lock{records->first};
    records->second.push_back(std::move(item));
  });
  struct restore_sink {
    restore_sink()                                       = default;
    restore_sink(restore_sink const&)                    = delete;
    auto operator=(restore_sink const&) -> restore_sink& = delete;
    ~restore_sink() {
      logging::set_sink({});
    }
  } const restore;
  host_parts parts;
  {
    auto       host    = parts.open(":memory:");
    auto const run_id  = start(host, R"lua(return workflow.complete("done"))lua");
    auto const settled = host.run_until_settled(run_id, std::chrono::seconds{20});
    REQUIRE(settled.has_value());
    REQUIRE(host.stop().has_value());

    std::scoped_lock const lock{records->first};
    auto const             admitted =
        std::ranges::find_if(records->second, [](kept const& item) { return item.message_ == "pending run admitted"; });
    REQUIRE(admitted != records->second.end());
    CHECK(admitted->component_ == "engine.workflow");
    CHECK(admitted->run_id_ == run_id);
    CHECK(admitted->trace_ == telemetry::run_trace(run_id, run_id));
  }
}

TEST_CASE("a store failure's message, which can hold a path or SQL, stays on stderr and out of the export",
          "[runtime][telemetry][log][leak]") {
  namespace logging      = centurion::engine::log;
  constexpr auto planted = std::string_view{"planted/secret/path"};

  installed_recorder recorder;
  auto               stderr_lines = std::make_shared<std::pair<std::mutex, std::string>>();
  logging::set_sink(telemetry::log_sink([stderr_lines](logging::record const& entry) {
    std::scoped_lock const lock{stderr_lines->first};
    stderr_lines->second += logging::stderr_text(entry);
    stderr_lines->second += '\n';
  }));
  struct restore_sink {
    restore_sink()                                       = default;
    restore_sink(restore_sink const&)                    = delete;
    auto operator=(restore_sink const&) -> restore_sink& = delete;
    ~restore_sink() {
      logging::set_sink({});
    }
  } const restore;

  host_parts parts;
  auto       host   = parts.open(":memory:");
  auto const run_id = start(host, R"lua(return workflow.complete("done"))lua");
  // A trigger on a table that does not exist makes every update of a run fail with SQLite's message, which names that
  // table: the test's stand-in for a message that holds a database path or a statement.
  char* message = nullptr;
  REQUIRE(sqlite3_exec(host.database().native_handle(),
                       std::format("CREATE TRIGGER planted_failure BEFORE UPDATE ON workflow_runs BEGIN "
                                   "INSERT INTO \"{}\" VALUES (1); END",
                                   planted)
                           .c_str(),
                       nullptr, nullptr, &message) == SQLITE_OK);
  // The scheduler's first pass fails, which it reports and stops on; stopping the runtime then returns that failure.
  REQUIRE(host.start().has_value());
  // Wait for the failure's record, not for a time: the pass may be slow under load.
  auto const reported = [&] {
    return std::ranges::any_of(recorder.logs(), [](telemetry::log_record const& record) {
      return record.body_.starts_with("scheduler stopped on an error");
    });
  };
  eventually(reported);
  static_cast<void>(host.stop());
  auto const logs = recorder.logs();
  REQUIRE_FALSE(logs.empty());
  for (auto const& record : logs) {
    CHECK_FALSE(mentions(record.attributes_, "planted"));
    CHECK_FALSE(record.body_.contains("planted"));
  }
  // The record says what failed by its code, and the message stays on stderr, where an operator looks first.
  CHECK(std::ranges::any_of(logs, [](telemetry::log_record const& record) {
    return record.body_.starts_with("scheduler stopped on an error") && mentions(record.attributes_, "store");
  }));
  std::scoped_lock const lock{stderr_lines->first};
  CHECK(stderr_lines->second.contains("planted/secret/path"));
}

TEST_CASE("a failed run counts as failed and carries its failure's code, never its message; its signals and timers show",
          "[runtime][telemetry][failure]") {
  installed_recorder recorder;
  host_parts         parts;
  auto               host   = parts.open(":memory:");
  auto const         run_id = run_through_signal(recorder, parts, host, R"lua(
workflow.sleep("settle", 20)
workflow.receive("go", "go")
workflow.fail(json.encode({ code = "refresh_failed", message = "planted-failure-message" }))
)lua");

  auto const spans = recorder.spans();
  auto const runs  = named(spans, "run");
  REQUIRE(runs.size() == 1U);
  CHECK(runs.front().status_ == telemetry::span_status::error);
  CHECK(text_attribute(runs.front(), "outcome") == "workflow.failed");
  CHECK(text_attribute(runs.front(), "error_code") == "refresh_failed");
  // The signal the run received is an event of its span, by name.
  REQUIRE(runs.front().events_.size() == 1U);
  CHECK(runs.front().events_.front().name_ == "signal.received");
  CHECK(mentions(runs.front().events_.front().attributes_, "go"));

  auto const metrics = recorder.metrics();
  CHECK(counted_metric(metrics, "engine.run.completed", "outcome", "failed") == 1);
  CHECK(counted_metric(metrics, "engine.run.completed", "outcome", "completed") == 0);
  CHECK(counted_metric(metrics, "engine.run.duration", "outcome", "failed") == 1);
  // A script run's definition name has a colon, which a label value may hold: the label keeps the name.
  CHECK(text_attribute(runs.front(), "definition") == "script:observed");
  CHECK(counted_metric(metrics, "engine.signal.received", "definition", "script:observed") == 1);
  CHECK(counted_metric(metrics, "engine.timer.fired", "definition", "script:observed") == 1);
  for (auto const& point : metrics) {
    // The signal's name is on the log record and the span event, never on a metric.
    CHECK_FALSE(has_key(point.attributes_, "signal"));
    CHECK_FALSE(mentions(point.attributes_, "planted"));
  }

  auto const logs  = recorder.logs();
  auto const ended = log_with_body(logs, "run ended");
  REQUIRE(ended.has_value());
  CHECK(ended->severity_ == telemetry::severity::warn);
  CHECK(log_text(*ended, "outcome") == "failed");
  CHECK(log_text(*ended, "error_code") == "refresh_failed");
  auto const received = log_with_body(logs, "signal received");
  REQUIRE(received.has_value());
  CHECK(log_text(*received, "signal") == "go");
  for (auto const& record : logs) {
    CHECK_FALSE(mentions(record.attributes_, "planted"));
  }
  for (auto const& item : spans) {
    CHECK_FALSE(mentions(item.attributes_, "planted"));
  }
  CHECK(engine_boundary_holds(recorder));
}

TEST_CASE("a cancelled run counts as cancelled", "[runtime][telemetry][failure]") {
  installed_recorder recorder;
  host_parts         parts;
  auto               host   = parts.open(":memory:");
  auto const         run_id = start(host, R"lua(workflow.receive("go", "go"))lua");
  auto const         wait   = host.run_until_settled(run_id, std::chrono::seconds{20});
  REQUIRE(wait.has_value());
  auto const run = host.workflows().run(run_id);
  REQUIRE(run.has_value());
  REQUIRE(run->has_value());
  auto const cancelled = host.controls().control(st::run_control_request{
      .operation_               = st::run_control_operation::cancel,
      .lineage_ref_             = std::nullopt,
      .run_id_                  = run_id,
      .expected_event_sequence_ = (*run)->last_event_sequence_,
      .correlation_id_          = run_id,
      .reason_                  = "test",
      .requested_at_            = rt::utc_now(),
      .request_ =
          st::request_identity{.scope_ = "local", .key_ = host.new_identifier(), .operation_digest_ = std::string(64, 'c')},
      .event_factory_ = [&host](std::string_view, std::string_view event_type, std::optional<std::string_view>,
                                std::uint64_t generation,
                                std::uint64_t) -> std::expected<st::run_control_event_values, st::error> {
        return st::run_control_event_values{
            .id_           = host.new_identifier(),
            .payload_json_ = std::format(R"json({{"schema_version":1,"control_generation":{},"event_type":"{}"}})json",
                                         generation, event_type)};
      },
  });
  REQUIRE(cancelled.has_value());

  auto const metrics = recorder.metrics();
  CHECK(counted_metric(metrics, "engine.run.completed", "outcome", "cancelled") == 1);
  auto const ended = log_with_body(recorder.logs(), "run ended");
  REQUIRE(ended.has_value());
  CHECK(ended->severity_ == telemetry::severity::warn);
  CHECK(log_text(*ended, "outcome") == "cancelled");
  CHECK(log_text(*ended, "error_code") == "cancelled");
}

TEST_CASE("a final attempt failure logs at error with final set, and a retry is counted once", "[runtime][telemetry][failure]") {
  installed_recorder recorder;
  host_parts         parts;
  auto               host    = parts.open(":memory:");
  auto const         run_id  = start(host, R"lua(
return workflow.complete(workflow.activity("fetch", "test.flaky@1", '{"fail":9,"secret":"planted-activity-input"}',
  { retry = { max_attempts = 2, initial_ms = 10, jitter = false } }))
)lua");
  auto const         settled = host.run_until_settled(run_id, std::chrono::seconds{20});
  REQUIRE(settled.has_value());
  REQUIRE(settled->run_.has_value());
  CHECK(settled->run_->status_ == st::run_status::failed);

  auto const spans    = recorder.spans();
  auto const attempts = named(spans, "activity.attempt");
  REQUIRE(attempts.size() == 2U);
  CHECK(bool_attribute(attempts[0], "final") == false);
  CHECK(integer_attribute(attempts[0], "retry_in_ms").has_value());
  CHECK(bool_attribute(attempts[1], "final") == true);
  CHECK_FALSE(integer_attribute(attempts[1], "retry_in_ms").has_value());
  CHECK(text_attribute(attempts[1], "error_code") == "busy");

  auto const metrics = recorder.metrics();
  CHECK(counted_metric(metrics, "engine.activity.retries", "error_code", "busy") == 1);
  auto severities = std::vector<telemetry::severity>{};
  for (auto const& record : recorder.logs()) {
    if (record.body_ == "activity attempt failed") {
      severities.push_back(record.severity_);
    }
  }
  std::ranges::sort(severities);
  CHECK(severities == std::vector{telemetry::severity::warn, telemetry::severity::error});
  CHECK(counted_metric(metrics, "engine.run.completed", "outcome", "failed") == 1);
}

TEST_CASE("the scheduler samples the backlog gauges from the database, and two readers agree", "[runtime][telemetry][gauge]") {
  auto const directory = std::filesystem::temp_directory_path() /
                         std::format("centurion-engine-gauges-{}", std::chrono::steady_clock::now().time_since_epoch().count());
  std::filesystem::create_directories(directory);
  auto const path = directory / "engine.db";

  installed_recorder recorder;
  host_parts         parts;
  {
    // Two runs wait on a signal, one waits for a sleep a long way off; no handler serves them.
    auto host = parts.open(path);
    REQUIRE(host.recover().has_value());
    for (auto index = 0; index < 2; ++index) {
      auto const run_id = start(host, R"lua(workflow.receive("go", "go"))lua");
      REQUIRE(host.run_until_settled(run_id, std::chrono::seconds{20}).has_value());
    }
    auto const sleeper = start(host, R"lua(workflow.sleep("long", 3600000))lua");
    REQUIRE(host.run_until_settled(sleeper, std::chrono::seconds{20}).has_value());

    auto const first  = host.activities().backlog();
    auto const second = parts.open(path).activities().backlog(); // another process's connection to the same file
    REQUIRE(first.has_value());
    REQUIRE(second.has_value());
    CHECK(first->runs_waiting_ == 3U);
    CHECK(first->timers_armed_ == 1U);
    CHECK(first->runs_running_ == 0U);
    CHECK(first->runs_waiting_ == second->runs_waiting_);
    CHECK(first->timers_armed_ == second->timers_armed_);
    CHECK(first->activities_pending_ == second->activities_pending_);

    // The scheduler exports them while it runs, on a short interval for the test.
  }
  auto host = rt::runtime::open(rt::runtime_options{
      .database_ = st::options{.path_ = path}, .extensions_ = parts.registry_, .gauge_interval_ = std::chrono::milliseconds{20}});
  REQUIRE(host.has_value());
  REQUIRE(host->start().has_value());
  eventually([&] {
    return std::ranges::any_of(recorder.metrics(), [](telemetry::metric_point const& point) {
      return point.name_ == "engine.timers.armed" && point.instrument_ == telemetry::instrument::gauge;
    });
  });
  REQUIRE(host->stop().has_value());

  auto const metrics = recorder.metrics();
  auto const latest  = [&](std::string_view name, std::string_view status) -> std::optional<double> {
    std::optional<double> value;
    for (auto const& point : metrics) {
      if (point.name_ != name || point.instrument_ != telemetry::instrument::gauge) {
        continue;
      }
      auto const matches = status.empty() || std::ranges::any_of(point.attributes_, [&](auto const& attribute) {
                             auto const* held = std::get_if<std::string>(&attribute.value_);
                             return attribute.key_ == "status" && held != nullptr && *held == status;
                           });
      if (matches) {
        value = point.value_;
      }
    }
    return value;
  };
  CHECK(latest("engine.runs.active", "waiting") == 3.0);
  CHECK(latest("engine.runs.active", "running") == 0.0);
  CHECK(latest("engine.runs.active", "pending") == 0.0);
  CHECK(latest("engine.runs.active", "suspended") == 0.0);
  CHECK(latest("engine.activities.pending", "") == 0.0);
  CHECK(latest("engine.activities.parked", "") == 0.0);
  CHECK(latest("engine.timers.armed", "") == 1.0);
  CHECK(engine_boundary_holds(recorder));

  std::error_code ignored;
  std::filesystem::remove_all(directory, ignored);
}

constexpr auto linger_script = R"lua(workflow.complete(workflow.activity("hold", "test.linger@1", "{}"))
)lua";

// Starts a run that holds one attempt and waits until a worker of @p host has it.
auto hold_an_attempt(rt::runtime& host, host_parts& parts) -> std::string {
  auto const run_id = start(host, linger_script);
  REQUIRE(host.start().has_value());
  eventually([&] { return parts.gate_->started_.load() >= 1; });
  return run_id;
}

TEST_CASE("activities recovered after a lease expires are counted by what recovery did with them",
          "[runtime][telemetry][recovery]") {
  auto const         directory = scratch_directory("recovered");
  auto const         path      = directory / "engine.db";
  installed_recorder recorder;
  host_parts         parts;
  {
    // The worker's lease is long and renewed rarely, so nothing here renews it: the test lets it expire.
    auto host = parts.open(path);
    static_cast<void>(hold_an_attempt(host, parts));
    execute_elsewhere(path, "UPDATE activities SET lease_expires_at = 1 WHERE status = 'running'");

    auto other = parts.open(path);
    REQUIRE(other.recover().has_value());
    parts.gate_->release_.store(true);
    static_cast<void>(host.stop());
  }
  auto const metrics = recorder.metrics();
  // One activity went back to pending, whichever pass found it; the counter's name and unit say what it counts.
  CHECK(counted_sum(metrics, "engine.activities.recovered", "kind", "returned_to_pending") == 1.0);
  CHECK(counted_sum(metrics, "engine.activities.recovered", "kind", "parked") == 0.0);
  CHECK(std::ranges::none_of(metrics, [](auto const& point) { return point.name_ == "engine.runs.recovered"; }));
  auto const counter =
      std::ranges::find_if(metrics, [](auto const& point) { return point.name_ == "engine.activities.recovered"; });
  REQUIRE(counter != metrics.end());
  CHECK(counter->unit_ == "{activity}");
  CHECK(engine_boundary_holds(recorder));

  std::error_code ignored;
  std::filesystem::remove_all(directory, ignored);
}

TEST_CASE("a heartbeat refused because the lease is no longer the worker's counts as a lost lease, by contract",
          "[runtime][telemetry][lease]") {
  auto const         directory = scratch_directory("lease-lost");
  auto const         path      = directory / "engine.db";
  installed_recorder recorder;
  host_parts         parts;
  {
    auto host = parts.open_short_leases(path);
    static_cast<void>(hold_an_attempt(host, parts));
    // Another process took the activity over: the lease's generation moved, so the worker's next renewal is refused.
    execute_elsewhere(path, "UPDATE activities SET lease_generation = lease_generation + 1 WHERE status = 'running'");
    eventually([&] {
      return std::ranges::any_of(recorder.metrics(),
                                 [](auto const& point) { return point.name_ == "engine.activity.lease_lost"; });
    });
    parts.gate_->release_.store(true);
    static_cast<void>(host.stop());
  }
  auto const metrics = recorder.metrics();
  CHECK(counted_sum(metrics, "engine.activity.lease_lost", "contract", "test.linger@1") >= 1.0);
  auto const counter =
      std::ranges::find_if(metrics, [](auto const& point) { return point.name_ == "engine.activity.lease_lost"; });
  REQUIRE(counter != metrics.end());
  CHECK(counter->unit_ == "{lease}");

  std::error_code ignored;
  std::filesystem::remove_all(directory, ignored);
}

TEST_CASE("a renewal that fails for another reason than a lost lease is not counted as one", "[runtime][telemetry][lease]") {
  auto const         directory = scratch_directory("lease-busy");
  auto const         path      = directory / "engine.db";
  installed_recorder recorder;
  host_parts         parts;
  {
    auto host = parts.open_short_leases(path);
    static_cast<void>(hold_an_attempt(host, parts));
    // Every renewal now fails inside SQLite, as a busy database would make it, though the lease is still the worker's.
    execute_elsewhere(path, "CREATE TRIGGER planted_renewal_failure BEFORE UPDATE OF heartbeat_at ON activity_attempts BEGIN "
                            "SELECT RAISE(ABORT, 'planted'); END");
    // Several renewals are tried while the attempt is held; none is a lost lease.
    std::this_thread::sleep_for(std::chrono::milliseconds{500});
    parts.gate_->release_.store(true);
    static_cast<void>(host.stop());
  }
  auto const metrics = recorder.metrics();
  CHECK(std::ranges::none_of(metrics, [](auto const& point) { return point.name_ == "engine.activity.lease_lost"; }));

  std::error_code ignored;
  std::filesystem::remove_all(directory, ignored);
}
