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
    auto const  fail     = activity.input_json_.contains(R"("fail":1)") ? 1 : 0;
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

struct host_parts {
  centurion::engine::async::thread_executor executor_;
  std::shared_ptr<ext::registry>            registry_ = std::make_shared<ext::registry>();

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

  // Two attempts: the first failed and was retried, the second completed; each keyed by the event that ended it.
  auto const attempts = named(spans, "activity.attempt");
  REQUIRE(attempts.size() == 2U);
  auto const retried = sequences_of(host, run_id, "activity.retry_scheduled");
  auto const done    = sequences_of(host, run_id, "activity.completed");
  REQUIRE(retried.size() == 1U);
  REQUIRE(done.size() == 1U);
  CHECK(attempts[0].span_id_ == telemetry::span_id_of(run_id, retried.front()));
  CHECK(attempts[0].status_ == telemetry::span_status::error);
  CHECK(attempts[1].span_id_ == telemetry::span_id_of(run_id, done.front()));
  CHECK(attempts[1].status_ == telemetry::span_status::ok);
  for (auto const& attempt : attempts) {
    CHECK(attempt.parent_span_id_ == root.span_id_);
    CHECK(text_attribute(attempt, "contract") == "test.flaky@1");
  }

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
  for (auto const& point : metrics) {
    CHECK_FALSE(mentions(point.attributes_, "planted"));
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

  // Each step span's id is the one its closing event names, so a restart cannot give a step a second span.
  auto const history = host.workflows().events(run_id);
  REQUIRE(history.has_value());
  for (auto const& item : spans) {
    if (item.name_ == "run") {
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
  std::this_thread::sleep_for(std::chrono::milliseconds{500});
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
