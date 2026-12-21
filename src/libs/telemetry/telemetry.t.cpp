// Contract tests for centurion.engine.telemetry's pipeline, installation and settings: the default does
// nothing, batches go by size or age, a full queue drops the oldest and counts it, and the loopback rule.
#include <catch2/catch_test_macros.hpp>

import std;
import centurion.engine.log;
import centurion.engine.telemetry;

namespace telemetry = centurion::engine::telemetry;

namespace {

// Records every batch it receives.
class recording_exporter final : public telemetry::exporter {
public:
  struct log {
    std::mutex                                        mutex_;
    std::condition_variable                           changed_;
    std::vector<std::vector<telemetry::span>>         spans_;
    std::vector<std::vector<telemetry::metric_point>> metrics_;
    std::vector<std::vector<telemetry::log_record>>   logs_;
  };

private:
  std::shared_ptr<log> _log;

public:
  explicit recording_exporter(std::shared_ptr<log> into) : _log(std::move(into)) {
  }

  auto export_spans(std::span<telemetry::span const> batch, std::chrono::steady_clock::time_point /*deadline*/) -> bool override {
    std::scoped_lock const lock{_log->mutex_};
    _log->spans_.emplace_back(batch.begin(), batch.end());
    _log->changed_.notify_all();
    return true;
  }
  auto export_metrics(std::span<telemetry::metric_point const> batch, std::chrono::steady_clock::time_point /*deadline*/)
      -> bool override {
    std::scoped_lock const lock{_log->mutex_};
    _log->metrics_.emplace_back(batch.begin(), batch.end());
    _log->changed_.notify_all();
    return true;
  }
  auto export_logs(std::span<telemetry::log_record const> batch, std::chrono::steady_clock::time_point /*deadline*/)
      -> bool override {
    std::scoped_lock const lock{_log->mutex_};
    _log->logs_.emplace_back(batch.begin(), batch.end());
    _log->changed_.notify_all();
    return true;
  }
};

auto named_span(std::string name) -> telemetry::span {
  return telemetry::span{.name_ = std::move(name)};
}

auto lookup_of(std::map<std::string, std::string, std::less<>> values) -> telemetry::environment {
  return [values = std::move(values)](std::string_view name) -> std::optional<std::string> {
    if (auto const found = values.find(name); found != values.end()) {
      return found->second;
    }
    return std::nullopt;
  };
}

} // namespace

TEST_CASE("with nothing installed, emit discards everything", "[telemetry]") {
  telemetry::install({});
  CHECK_FALSE(telemetry::installed());
  telemetry::emit(named_span("run"));
  telemetry::emit(telemetry::metric_point{.name_ = "engine.run.pickup_delay"});
  telemetry::emit(telemetry::log_record{.body_ = "ignored"});
  CHECK_FALSE(telemetry::installed());
}

TEST_CASE("an installed pipeline receives what is emitted", "[telemetry]") {
  auto recorded = std::make_shared<recording_exporter::log>();
  auto active   = std::make_shared<telemetry::pipeline>(std::make_unique<recording_exporter>(recorded));
  telemetry::install(active);
  CHECK(telemetry::installed());
  telemetry::emit(named_span("run"));
  telemetry::emit(telemetry::log_record{.body_ = "started"});
  REQUIRE(active->flush(std::chrono::seconds{5}));
  telemetry::install({});
  CHECK_FALSE(telemetry::installed());
  telemetry::emit(named_span("after"));
  REQUIRE(active->flush(std::chrono::seconds{5}));

  std::scoped_lock const lock{recorded->mutex_};
  REQUIRE(recorded->spans_.size() == 1);
  REQUIRE(recorded->spans_.front().size() == 1);
  CHECK(recorded->spans_.front().front().name_ == "run");
  REQUIRE(recorded->logs_.size() == 1);
  CHECK(recorded->logs_.front().front().body_ == "started");
}

TEST_CASE("a batch goes when max_batch items wait, without waiting for the delay", "[telemetry]") {
  auto                recorded = std::make_shared<recording_exporter::log>();
  telemetry::pipeline active{std::make_unique<recording_exporter>(recorded),
                             telemetry::batch_options{.max_batch_ = 3, .max_delay_ = std::chrono::hours{1}}};
  for (auto index = 0; index < 3; ++index) {
    active.submit(named_span(std::format("s{}", index)));
  }
  std::unique_lock lock{recorded->mutex_};
  REQUIRE(recorded->changed_.wait_for(lock, std::chrono::seconds{5}, [&] { return !recorded->spans_.empty(); }));
  CHECK(recorded->spans_.front().size() == 3);
}

TEST_CASE("a batch goes max_delay after its first item", "[telemetry]") {
  auto                recorded = std::make_shared<recording_exporter::log>();
  telemetry::pipeline active{std::make_unique<recording_exporter>(recorded),
                             telemetry::batch_options{.max_batch_ = 100, .max_delay_ = std::chrono::milliseconds{50}}};
  active.submit(named_span("lonely"));
  std::unique_lock lock{recorded->mutex_};
  REQUIRE(recorded->changed_.wait_for(lock, std::chrono::seconds{5}, [&] { return !recorded->spans_.empty(); }));
  CHECK(recorded->spans_.front().front().name_ == "lonely");
}

TEST_CASE("a full queue drops the oldest item and counts it", "[telemetry]") {
  // An exporter that blocks until released, so the queue fills behind it.
  struct gate {
    std::mutex              mutex_;
    std::condition_variable changed_;
    bool                    open_{};
    bool                    entered_{};
  };
  class blocking_exporter final : public telemetry::exporter {
    std::shared_ptr<gate>                    _gate;
    std::shared_ptr<recording_exporter::log> _log;

  public:
    blocking_exporter(std::shared_ptr<gate> held, std::shared_ptr<recording_exporter::log> into)
        : _gate(std::move(held)), _log(std::move(into)) {
    }
    auto export_spans(std::span<telemetry::span const> batch, std::chrono::steady_clock::time_point /*deadline*/)
        -> bool override {
      {
        std::unique_lock lock{_gate->mutex_};
        _gate->entered_ = true;
        _gate->changed_.notify_all();
        _gate->changed_.wait(lock, [&] { return _gate->open_; });
      }
      std::scoped_lock const lock{_log->mutex_};
      _log->spans_.emplace_back(batch.begin(), batch.end());
      return true;
    }
    auto export_metrics(std::span<telemetry::metric_point const> batch, std::chrono::steady_clock::time_point /*deadline*/)
        -> bool override {
      std::scoped_lock const lock{_log->mutex_};
      _log->metrics_.emplace_back(batch.begin(), batch.end());
      return true;
    }
    auto export_logs(std::span<telemetry::log_record const> /*batch*/, std::chrono::steady_clock::time_point /*deadline*/)
        -> bool override {
      return true;
    }
  };

  auto                held     = std::make_shared<gate>();
  auto                recorded = std::make_shared<recording_exporter::log>();
  telemetry::pipeline active{std::make_unique<blocking_exporter>(held, recorded),
                             telemetry::batch_options{.max_batch_ = 1, .max_delay_ = std::chrono::hours{1}, .max_queue_ = 2}};
  active.submit(named_span("first")); // taken by the exporter, which blocks
  {
    std::unique_lock lock{held->mutex_};
    REQUIRE(held->changed_.wait_for(lock, std::chrono::seconds{5}, [&] { return held->entered_; }));
  }
  // Submitting never blocks on the exporter: the queue holds two, so a, b, c drops a.
  auto const started = std::chrono::steady_clock::now();
  active.submit(named_span("a"));
  active.submit(named_span("b"));
  active.submit(named_span("c"));
  CHECK(std::chrono::steady_clock::now() - started < std::chrono::seconds{1});
  CHECK(active.dropped() == 1);
  {
    std::scoped_lock const lock{held->mutex_};
    held->open_ = true;
  }
  held->changed_.notify_all();
  REQUIRE(active.flush(std::chrono::seconds{5}));

  std::scoped_lock const   lock{recorded->mutex_};
  std::vector<std::string> names;
  for (auto const& batch : recorded->spans_) {
    for (auto const& item : batch) {
      names.push_back(item.name_);
    }
  }
  CHECK(names == std::vector<std::string>{"first", "b", "c"});
  auto reported = 0.0;
  for (auto const& batch : recorded->metrics_) {
    for (auto const& point : batch) {
      if (point.name_ == telemetry::dropped_metric) {
        CHECK(point.instrument_ == telemetry::instrument::counter);
        reported += point.value_;
      }
    }
  }
  CHECK(reported == 1.0);
}

TEST_CASE("shutdown flushes what is queued and later submits are discarded", "[telemetry]") {
  auto                recorded = std::make_shared<recording_exporter::log>();
  telemetry::pipeline active{std::make_unique<recording_exporter>(recorded),
                             telemetry::batch_options{.max_batch_ = 100, .max_delay_ = std::chrono::hours{1}}};
  active.submit(named_span("queued"));
  active.shutdown();
  active.submit(named_span("late"));
  active.shutdown();
  std::scoped_lock const lock{recorded->mutex_};
  REQUIRE(recorded->spans_.size() == 1);
  CHECK(recorded->spans_.front().front().name_ == "queued");
}

TEST_CASE("endpoints: loopback hosts are accepted, with the default port and a base path", "[telemetry]") {
  auto const plain = telemetry::parse_endpoint("http://localhost:4318", false);
  REQUIRE(plain);
  CHECK(plain->host_ == "localhost");
  CHECK(plain->port_ == 4318);
  CHECK(plain->base_path_.empty());

  auto const defaulted = telemetry::parse_endpoint("HTTP://127.0.0.1/otlp/", false);
  REQUIRE(defaulted);
  CHECK(defaulted->host_ == "127.0.0.1");
  CHECK(defaulted->port_ == 4318);
  CHECK(defaulted->base_path_ == "/otlp");

  auto const ipv6 = telemetry::parse_endpoint("http://[::1]:9999", false);
  REQUIRE(ipv6);
  CHECK(ipv6->host_ == "::1");
  CHECK(ipv6->port_ == 9999);

  CHECK(telemetry::parse_endpoint("http://127.42.0.9:1", false));
}

TEST_CASE("endpoints: https, remote hosts and malformed URLs are refused", "[telemetry]") {
  auto const tls = telemetry::parse_endpoint("https://localhost:4318", false);
  REQUIRE_FALSE(tls);
  CHECK(tls.error().code() == telemetry::error_code::tls_unsupported);
  CHECK_FALSE(telemetry::parse_endpoint("https://localhost:4318", true));

  for (auto const* remote : {"http://collector.example:4318", "http://10.0.0.2:4318", "http://[2001:db8::1]:4318",
                             "http://localhost.example:4318", "http://128.0.0.1"}) {
    auto const refused = telemetry::parse_endpoint(remote, false);
    REQUIRE_FALSE(refused);
    CHECK(refused.error().code() == telemetry::error_code::remote_refused);
  }

  for (auto const* malformed :
       {"localhost:4318", "ftp://localhost", "http://", "http://:4318", "http://localhost:0", "http://localhost:70000",
        "http://localhost:43x", "http://user@localhost", "http://localhost/?q=1", "http://::1:4318", "http://[::1"}) {
    auto const refused = telemetry::parse_endpoint(malformed, false);
    REQUIRE_FALSE(refused);
    CHECK(refused.error().code() == telemetry::error_code::malformed_endpoint);
  }
}

TEST_CASE("endpoints: a remote host is used when remote export is allowed", "[telemetry]") {
  auto const allowed = telemetry::parse_endpoint("http://collector.example:4318", true);
  REQUIRE(allowed);
  CHECK(allowed->host_ == "collector.example");
  CHECK_FALSE(allowed->loopback());
}

TEST_CASE("settings: off without an endpoint or when the SDK is disabled", "[telemetry]") {
  auto const none = telemetry::settings_from(lookup_of({}), "centurion-workflow");
  REQUIRE(none);
  CHECK_FALSE(none->has_value());

  auto const blank = telemetry::settings_from(lookup_of({{"OTEL_EXPORTER_OTLP_ENDPOINT", "  "}}), "centurion-workflow");
  REQUIRE(blank);
  CHECK_FALSE(blank->has_value());

  auto const disabled = telemetry::settings_from(
      lookup_of({{"OTEL_EXPORTER_OTLP_ENDPOINT", "http://localhost:4318"}, {"OTEL_SDK_DISABLED", "TRUE"}}), "centurion-workflow");
  REQUIRE(disabled);
  CHECK_FALSE(disabled->has_value());
}

TEST_CASE("settings: the endpoint, the service name and the remote opt-in", "[telemetry]") {
  auto const local =
      telemetry::settings_from(lookup_of({{"OTEL_EXPORTER_OTLP_ENDPOINT", "http://localhost:4318"}}), "centurion-workflow");
  REQUIRE(local);
  REQUIRE(local->has_value());
  CHECK((*local)->service_name_ == "centurion-workflow");
  CHECK_FALSE((*local)->allow_remote_);

  auto const named = telemetry::settings_from(
      lookup_of({{"OTEL_EXPORTER_OTLP_ENDPOINT", "http://localhost:4318"}, {"OTEL_SERVICE_NAME", "library-app"}}),
      "centurion-workflow");
  REQUIRE(named);
  CHECK((*named)->service_name_ == "library-app");

  auto const refused =
      telemetry::settings_from(lookup_of({{"OTEL_EXPORTER_OTLP_ENDPOINT", "http://collector.example:4318"}}), "x");
  REQUIRE_FALSE(refused);
  CHECK(refused.error().code() == telemetry::error_code::remote_refused);

  for (auto const* not_one : {"true", "yes", "0", ""}) {
    CHECK_FALSE(telemetry::settings_from(
        lookup_of({{"OTEL_EXPORTER_OTLP_ENDPOINT", "http://collector.example:4318"}, {"CENTURION_OTLP_ALLOW_REMOTE", not_one}}),
        "x"));
  }
  auto const allowed = telemetry::settings_from(
      lookup_of({{"OTEL_EXPORTER_OTLP_ENDPOINT", "http://collector.example:4318"}, {"CENTURION_OTLP_ALLOW_REMOTE", "1"}}), "x");
  REQUIRE(allowed);
  REQUIRE(allowed->has_value());
  CHECK((*allowed)->allow_remote_);
  CHECK((*allowed)->endpoint_.host_ == "collector.example");
}

TEST_CASE("install_from: no endpoint installs nothing and reports nothing", "[telemetry]") {
  telemetry::install({});
  std::vector<std::string> reports;
  auto const               active = telemetry::install_from(lookup_of({}), "centurion-workflow",
                                                            [&](std::string_view message) { reports.emplace_back(message); });
  CHECK(active == nullptr);
  CHECK_FALSE(telemetry::installed());
  CHECK(reports.empty());
}

TEST_CASE("install_from: a refused endpoint is reported once and nothing is installed", "[telemetry]") {
  telemetry::install({});
  for (auto const* url : {"http://collector.example:4318", "https://localhost:4318"}) {
    std::vector<std::string> reports;
    auto const active = telemetry::install_from(lookup_of({{"OTEL_EXPORTER_OTLP_ENDPOINT", url}}), "centurion-workflow",
                                                [&](std::string_view message) { reports.emplace_back(message); });
    CHECK(active == nullptr);
    CHECK_FALSE(telemetry::installed());
    telemetry::emit(named_span("run"));
    REQUIRE(reports.size() == 1);
    CHECK(reports.front().contains("refused"));
    CHECK(reports.front().contains(url));
  }
}

TEST_CASE("install_from: a remote endpoint is installed with CENTURION_OTLP_ALLOW_REMOTE=1", "[telemetry]") {
  telemetry::install({});
  std::vector<std::string> reports;
  auto const               active = telemetry::install_from(
      lookup_of({{"OTEL_EXPORTER_OTLP_ENDPOINT", "http://collector.example:4318"}, {"CENTURION_OTLP_ALLOW_REMOTE", "1"}}),
      "centurion-workflow", [&](std::string_view message) { reports.emplace_back(message); });
  REQUIRE(active != nullptr);
  CHECK(telemetry::installed());
  CHECK(reports.empty());
  telemetry::install({});
  active->shutdown();
}

TEST_CASE("identities: a UUID is its own trace id, and a step's span id derives from (identity, sequence)", "[telemetry]") {
  auto const trace = telemetry::trace_id_of("01980000-0000-7000-8000-0000000000ab");
  CHECK(trace == telemetry::trace_id{0x01, 0x98, 0, 0, 0, 0, 0x70, 0, 0x80, 0, 0, 0, 0, 0, 0, 0xab});
  // Not a UUID: hashed, and the same in every call.
  CHECK(telemetry::trace_id_of("run-1") == telemetry::trace_id_of("run-1"));
  CHECK(telemetry::trace_id_of("run-1") != telemetry::trace_id_of("run-2"));

  // SHA-256("run\n3") begins 828aad88c0d99b89; the span id is its first 8 bytes, the same after a restart.
  auto const step = telemetry::span_id_of("run", 3);
  CHECK(step == telemetry::span_id{0x82, 0x8a, 0xad, 0x88, 0xc0, 0xd9, 0x9b, 0x89});
  CHECK(step == telemetry::span_id_of("run", 3));
  CHECK(step != telemetry::span_id_of("run", 4));
  CHECK(step != telemetry::span_id_of("other", 3));
  CHECK(telemetry::span_id_of("run", 0) != step);
}

namespace {

// Installs the log bridge, with nothing beside it, at the trace level for one test, and restores the defaults.
class bridged_logs {
public:
  bridged_logs() {
    centurion::engine::log::set_level(centurion::engine::log::level::trace);
    centurion::engine::log::set_sink(telemetry::log_sink({}));
  }
  bridged_logs(bridged_logs const&)                    = delete;
  auto operator=(bridged_logs const&) -> bridged_logs& = delete;
  ~bridged_logs() {
    centurion::engine::log::set_sink({});
    centurion::engine::log::set_level(centurion::engine::log::level::info);
  }
};

auto text_of(telemetry::attribute const& item) -> std::string {
  return std::get<std::string>(item.value_);
}

} // namespace

TEST_CASE("a run's trace context is its root's trace and its own span", "[telemetry]") {
  auto const context = telemetry::run_trace("01980000-0000-7000-8000-0000000000ab", "child-run");
  CHECK(context.trace_id_ == telemetry::trace_id_of("01980000-0000-7000-8000-0000000000ab"));
  CHECK(context.span_id_ == telemetry::span_id_of("child-run", 0));
}

TEST_CASE("a log record becomes an OTLP log record: severity, body, component and fields, trace and span", "[telemetry]") {
  namespace logging = centurion::engine::log;
  std::array const fields{logging::field{"run_id", "r-1"}, logging::field{"sequence", 7}, logging::field{"held", true}};
  auto const       context = telemetry::run_trace("root", "r-1");
  auto const       now     = std::chrono::system_clock::now();
  auto const       item    = telemetry::to_log_record(logging::record{.level_     = logging::level::warn,
                                                                      .message_   = "lease not renewed",
                                                                      .time_      = now,
                                                                      .component_ = "engine.workflow",
                                                                      .fields_    = fields,
                                                                      .trace_     = context});
  CHECK(item.time_ == now);
  CHECK(item.severity_ == telemetry::severity::warn);
  CHECK(item.body_ == "lease not renewed");
  REQUIRE(item.attributes_.size() == 4);
  CHECK(item.attributes_[0].key_ == "component");
  CHECK(text_of(item.attributes_[0]) == "engine.workflow");
  CHECK(item.attributes_[1].key_ == "run_id");
  CHECK(text_of(item.attributes_[1]) == "r-1");
  CHECK(std::get<std::int64_t>(item.attributes_[2].value_) == 7);
  CHECK(std::get<bool>(item.attributes_[3].value_));
  CHECK(item.trace_id_ == context.trace_id_);
  CHECK(item.span_id_ == context.span_id_);

  auto const bare = telemetry::to_log_record(logging::record{.level_     = logging::level::critical,
                                                             .message_   = "formatted 1",
                                                             .time_      = now,
                                                             .component_ = {},
                                                             .fields_    = {},
                                                             .trace_     = std::nullopt});
  CHECK(bare.severity_ == telemetry::severity::critical);
  CHECK(bare.attributes_.empty());
  CHECK_FALSE(bare.trace_id_.has_value());
  CHECK_FALSE(bare.span_id_.has_value());
}

TEST_CASE("the log sink sends records to the installed pipeline and to the sink beside it", "[telemetry]") {
  namespace logging                 = centurion::engine::log;
  auto                     recorded = std::make_shared<recording_exporter::log>();
  auto                     active   = std::make_shared<telemetry::pipeline>(std::make_unique<recording_exporter>(recorded));
  std::vector<std::string> beside;
  logging::set_level(logging::level::trace);
  logging::set_sink(telemetry::log_sink([&](logging::record const& entry) { beside.emplace_back(entry.message_); }));

  logging::logger{"engine.test"}.info("before install");
  telemetry::install(active);
  {
    logging::scoped_trace const inside{telemetry::run_trace("root", "r-1")};
    logging::logger{"engine.test"}.info("inside a span", {{"run_id", "r-1"}});
  }
  telemetry::install({});
  REQUIRE(active->flush(std::chrono::seconds{5}));
  logging::set_sink({});
  logging::set_level(logging::level::info);

  CHECK(beside == std::vector<std::string>{"before install", "inside a span"});
  std::scoped_lock const lock{recorded->mutex_};
  REQUIRE(recorded->logs_.size() == 1);
  REQUIRE(recorded->logs_.front().size() == 1);
  auto const& item = recorded->logs_.front().front();
  CHECK(item.body_ == "inside a span");
  CHECK(item.trace_id_ == telemetry::trace_id_of("root"));
  CHECK(item.span_id_ == telemetry::span_id_of("r-1", 0));
}

TEST_CASE("with nothing installed, the log sink sends nothing", "[telemetry]") {
  telemetry::install({});
  bridged_logs const bridge;
  centurion::engine::log::logger{"engine.test"}.warn("no pipeline");
  CHECK_FALSE(telemetry::installed());
}

TEST_CASE("a local-only log field reaches the sink beside the bridge and never the export", "[telemetry]") {
  namespace logging = centurion::engine::log;
  std::array const fields{logging::field{"error_code", "sqlite"}, logging::field::local("error", "no such table: /db/path"),
                          logging::field{"run_id", "r-1"}};
  auto const       record = logging::record{.level_     = logging::level::warn,
                                            .message_   = "store failed",
                                            .time_      = std::chrono::system_clock::now(),
                                            .component_ = "engine.test",
                                            .fields_    = fields,
                                            .trace_     = std::nullopt};
  CHECK(logging::stderr_text(record).contains("error=\"no such table: /db/path\""));

  auto const item = telemetry::to_log_record(record);
  REQUIRE(item.attributes_.size() == 3); // the component, the code and the run
  CHECK(item.attributes_[1].key_ == "error_code");
  CHECK(item.attributes_[2].key_ == "run_id");
}

TEST_CASE("label values: a matching value passes, the 65th distinct and a non-matching one become other and are counted",
          "[telemetry][labels]") {
  auto const recorded = std::make_shared<recording_exporter::log>();
  auto const active   = std::make_shared<telemetry::pipeline>(std::make_unique<recording_exporter>(recorded));
  telemetry::install(active);

  constexpr auto metric = "engine.test.labels";
  for (std::size_t index = 0; index < telemetry::label_value_limit; ++index) {
    auto const value = std::format("definition-{}", index);
    CHECK(telemetry::bounded_label(metric, "definition", value) == value);
  }
  // The 65th distinct value is folded; every value already admitted keeps passing.
  CHECK(telemetry::bounded_label(metric, "definition", "one-too-many") == "other");
  CHECK(telemetry::bounded_label(metric, "definition", "one-too-many") == "other");
  CHECK(telemetry::bounded_label(metric, "definition", "definition-7") == "definition-7");
  // Another label of the same metric, and another metric, have their own count.
  CHECK(telemetry::bounded_label(metric, "contract", "one-too-many") == "one-too-many");
  CHECK(telemetry::bounded_label("engine.test.other_metric", "definition", "one-too-many") == "one-too-many");

  // A value that does not match is never exported: a path, a space, a first character outside the set, too long.
  CHECK(telemetry::bounded_label("engine.test.shape", "definition", "/home/user/secret") == "other");
  CHECK(telemetry::bounded_label("engine.test.shape", "definition", "has space") == "other");
  CHECK(telemetry::bounded_label("engine.test.shape", "definition", "-leading") == "other");
  CHECK(telemetry::bounded_label("engine.test.shape", "definition", "") == "other");
  CHECK(telemetry::bounded_label("engine.test.shape", "definition", std::string(65, 'a')) == "other");
  CHECK(telemetry::bounded_label("engine.test.shape", "definition", std::string(64, 'a')) == std::string(64, 'a'));
  CHECK(telemetry::bounded_label("engine.test.shape", "definition", "a.b_c@d/e-f") == "a.b_c@d/e-f");
  // A script run's definition is `script:<name>`: the colon passes inside a value, never as its first character.
  CHECK(telemetry::bounded_label("engine.test.shape", "definition", "script:observed") == "script:observed");
  CHECK(telemetry::bounded_label("engine.test.shape", "definition", ":leading") == "other");

  REQUIRE(active->flush(std::chrono::seconds{5}));
  telemetry::install({});
  active->shutdown();

  auto overflow_for = [&](std::string_view name) {
    auto                   total = 0.0;
    std::scoped_lock const lock{recorded->mutex_};
    for (auto const& batch : recorded->metrics_) {
      for (auto const& point : batch) {
        if (point.name_ == telemetry::label_overflow_metric && !point.attributes_.empty() &&
            std::get<std::string>(point.attributes_.front().value_) == name) {
          total += point.value_;
        }
      }
    }
    return total;
  };
  // "one-too-many" twice is one distinct dropped value.
  CHECK(overflow_for(metric) == 1.0);
  // Six distinct values that do not match: each counted once.
  CHECK(overflow_for("engine.test.shape") == 6.0);
  CHECK(overflow_for("engine.test.other_metric") == 0.0);
}
