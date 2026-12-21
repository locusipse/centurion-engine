// The OTLP/HTTP JSON exporter against a fake collector on loopback: the three paths, valid OTLP JSON,
// cumulative metrics, failures reported at most once a minute, and nothing sent without an endpoint.
#include <catch2/catch_test_macros.hpp>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

import std;
import centurion.engine.json;
import centurion.engine.log;
import centurion.engine.telemetry;

namespace telemetry = centurion::engine::telemetry;
namespace json      = centurion::engine::json;

namespace {

// One request the fake collector received.
struct received {
  std::string method_;
  std::string path_;
  std::string content_type_;
  std::string body_;
};

// A minimal HTTP/1.1 collector on 127.0.0.1: records each request and answers with a fixed status.
class fake_collector {
  int                     _listener{-1};
  std::uint16_t           _port{};
  int                     _status;
  std::atomic<bool>       _stop{false};
  std::atomic<int>        _connections{0};
  std::mutex              _mutex;
  std::condition_variable _changed;
  std::vector<received>   _requests;
  std::thread             _thread;

  static auto header(std::string_view head, std::string_view name) -> std::string {
    auto lowered = std::string{head};
    std::ranges::transform(lowered, lowered.begin(),
                           [](unsigned char letter) { return static_cast<char>(std::tolower(letter)); });
    auto const at = lowered.find(std::format("\r\n{}:", name));
    if (at == std::string::npos) {
      return {};
    }
    auto const start = head.find_first_not_of(' ', at + name.size() + 3);
    auto const end   = head.find("\r\n", start);
    return std::string{head.substr(start, end - start)};
  }

  auto serve(int connection) -> void {
    std::string            data;
    std::array<char, 4096> buffer{};
    std::size_t            header_end = std::string::npos;
    std::size_t            length     = 0;
    while (true) {
      if (header_end == std::string::npos) {
        header_end = data.find("\r\n\r\n");
        if (header_end != std::string::npos) {
          length = static_cast<std::size_t>(std::stoul(header(data.substr(0, header_end + 2), "content-length")));
        }
      }
      if (header_end != std::string::npos && data.size() >= header_end + 4 + length) {
        break;
      }
      auto const count = ::recv(connection, buffer.data(), buffer.size(), 0);
      if (count <= 0) {
        return;
      }
      data.append(buffer.data(), static_cast<std::size_t>(count));
    }
    auto const head   = data.substr(0, header_end + 2);
    auto const first  = head.substr(0, head.find("\r\n"));
    auto const space1 = first.find(' ');
    auto const space2 = first.find(' ', space1 + 1);
    received   request{.method_       = first.substr(0, space1),
                       .path_         = first.substr(space1 + 1, space2 - space1 - 1),
                       .content_type_ = header(head, "content-type"),
                       .body_         = data.substr(header_end + 4, length)};
    auto const reply = std::format("HTTP/1.1 {} X\r\nContent-Length: 2\r\nConnection: close\r\n\r\n{{}}", _status);
    ::send(connection, reply.data(), reply.size(), 0);
    std::scoped_lock const lock{_mutex};
    _requests.push_back(std::move(request));
    _changed.notify_all();
  }

public:
  explicit fake_collector(int status = 200) : _status(status) {
    _listener = ::socket(AF_INET, SOCK_STREAM, 0);
    REQUIRE(_listener >= 0);
    sockaddr_in address{};
    address.sin_family      = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port        = 0;
    REQUIRE(::bind(_listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0);
    REQUIRE(::listen(_listener, 16) == 0);
    socklen_t size = sizeof(address);
    REQUIRE(::getsockname(_listener, reinterpret_cast<sockaddr*>(&address), &size) == 0);
    _port   = ntohs(address.sin_port);
    _thread = std::thread([this] {
      while (!_stop.load()) {
        pollfd waiting{.fd = _listener, .events = POLLIN, .revents = 0};
        if (::poll(&waiting, 1, 50) <= 0) {
          continue;
        }
        auto const connection = ::accept(_listener, nullptr, nullptr);
        if (connection < 0) {
          continue;
        }
        _connections.fetch_add(1);
        serve(connection);
        ::close(connection);
      }
    });
  }
  fake_collector(fake_collector const&)                    = delete;
  auto operator=(fake_collector const&) -> fake_collector& = delete;
  ~fake_collector() {
    _stop.store(true);
    _thread.join();
    ::close(_listener);
  }

  [[nodiscard]] auto url() const -> std::string {
    return std::format("http://127.0.0.1:{}", _port);
  }
  [[nodiscard]] auto connections() const -> int {
    return _connections.load();
  }
  auto wait_for(std::size_t count) -> std::vector<received> {
    std::unique_lock lock{_mutex};
    _changed.wait_for(lock, std::chrono::seconds{10}, [&] { return _requests.size() >= count; });
    return _requests;
  }
};

auto lookup_of(std::map<std::string, std::string, std::less<>> values) -> telemetry::environment {
  return [values = std::move(values)](std::string_view name) -> std::optional<std::string> {
    if (auto const found = values.find(name); found != values.end()) {
      return found->second;
    }
    return std::nullopt;
  };
}

auto find_path(std::vector<received> const& requests, std::string_view path) -> received const* {
  auto const found = std::ranges::find(requests, path, &received::path_);
  return found == requests.end() ? nullptr : &*found;
}

auto text_at(json::document const& document, std::string_view pointer) -> std::string {
  auto const value = document.at_pointer(pointer);
  REQUIRE(value);
  auto const text = value->get<std::string_view>();
  REQUIRE(text);
  return std::string{*text};
}

auto int_at(json::document const& document, std::string_view pointer) -> std::int64_t {
  auto const value = document.at_pointer(pointer);
  REQUIRE(value);
  auto const number = value->get<std::int64_t>();
  REQUIRE(number);
  return *number;
}

auto size_at(json::document const& document, std::string_view pointer) -> std::size_t {
  auto const value = document.at_pointer(pointer);
  REQUIRE(value);
  auto const items = value->get_array();
  REQUIRE(items);
  std::size_t count = 0;
  for ([[maybe_unused]] auto const& item : *items) {
    ++count;
  }
  return count;
}

auto is_hex(std::string_view text, std::size_t length) -> bool {
  return text.size() == length && std::ranges::all_of(text, [](char letter) {
           return (letter >= '0' && letter <= '9') || (letter >= 'a' && letter <= 'f');
         });
}

auto sample_ids() -> std::pair<telemetry::trace_id, telemetry::span_id> {
  telemetry::trace_id trace{};
  telemetry::span_id  span{};
  for (std::size_t index = 0; index < trace.size(); ++index) {
    trace.at(index) = static_cast<std::uint8_t>(index + 1);
  }
  for (std::size_t index = 0; index < span.size(); ++index) {
    span.at(index) = static_cast<std::uint8_t>(0xA0 + index);
  }
  return {trace, span};
}

} // namespace

TEST_CASE("the exporter posts the three signals as OTLP JSON to a loopback collector", "[telemetry][otlp]") {
  fake_collector           collector;
  std::vector<std::string> reports;
  telemetry::install({});
  auto const active =
      telemetry::install_from(lookup_of({{"OTEL_EXPORTER_OTLP_ENDPOINT", collector.url()}, {"OTEL_SERVICE_NAME", "engine-test"}}),
                              "centurion-workflow", [&](std::string_view message) { reports.emplace_back(message); });
  REQUIRE(active != nullptr);

  auto const [trace, span] = sample_ids();
  auto const now           = std::chrono::system_clock::now();
  telemetry::emit(
      telemetry::span{.trace_id_   = trace,
                      .span_id_    = span,
                      .name_       = "run",
                      .start_      = now - std::chrono::milliseconds{5},
                      .end_        = now,
                      .status_     = telemetry::span_status::error,
                      .attributes_ = {{"run_id", std::string{"r-1"}}, {"events", std::int64_t{3}}, {"child", false}}});
  telemetry::emit(telemetry::metric_point{.name_       = "engine.activity.duration",
                                          .unit_       = "ms",
                                          .instrument_ = telemetry::instrument::histogram,
                                          .value_      = 7.0,
                                          .attributes_ = {{"contract", std::string{"scan"}}},
                                          .time_       = now});
  telemetry::emit(telemetry::metric_point{.name_       = "engine.activity.duration",
                                          .unit_       = "ms",
                                          .instrument_ = telemetry::instrument::histogram,
                                          .value_      = 300.0,
                                          .attributes_ = {{"contract", std::string{"scan"}}},
                                          .time_       = now});
  telemetry::emit(telemetry::metric_point{
      .name_ = "engine.daemon.connections", .instrument_ = telemetry::instrument::up_down_counter, .value_ = -1.0, .time_ = now});
  telemetry::emit(telemetry::log_record{.time_       = now,
                                        .severity_   = telemetry::severity::warn,
                                        .body_       = "lease expired",
                                        .attributes_ = {{"component", std::string{"engine.scheduler"}}},
                                        .trace_id_   = trace,
                                        .span_id_    = span});
  REQUIRE(active->flush(std::chrono::seconds{10}));
  telemetry::install({});
  active->shutdown();

  auto const requests = collector.wait_for(3);
  CHECK(reports.empty());
  for (auto const& request : requests) {
    CHECK(request.method_ == "POST");
    CHECK(request.content_type_ == "application/json");
  }

  auto const* traces = find_path(requests, "/v1/traces");
  REQUIRE(traces != nullptr);
  auto const spans = json::document::parse(traces->body_);
  REQUIRE(spans);
  CHECK(text_at(*spans, "/resourceSpans/0/resource/attributes/0/key") == "service.name");
  CHECK(text_at(*spans, "/resourceSpans/0/resource/attributes/0/value/stringValue") == "engine-test");
  CHECK(text_at(*spans, "/resourceSpans/0/scopeSpans/0/scope/name") == "centurion.engine");
  auto const trace_hex = text_at(*spans, "/resourceSpans/0/scopeSpans/0/spans/0/traceId");
  CHECK(is_hex(trace_hex, 32));
  CHECK(trace_hex == "0102030405060708090a0b0c0d0e0f10");
  CHECK(text_at(*spans, "/resourceSpans/0/scopeSpans/0/spans/0/spanId") == "a0a1a2a3a4a5a6a7");
  CHECK(text_at(*spans, "/resourceSpans/0/scopeSpans/0/spans/0/name") == "run");
  CHECK(int_at(*spans, "/resourceSpans/0/scopeSpans/0/spans/0/kind") == 1);
  CHECK(int_at(*spans, "/resourceSpans/0/scopeSpans/0/spans/0/status/code") == 2);
  auto const start = std::stoll(text_at(*spans, "/resourceSpans/0/scopeSpans/0/spans/0/startTimeUnixNano"));
  auto const end   = std::stoll(text_at(*spans, "/resourceSpans/0/scopeSpans/0/spans/0/endTimeUnixNano"));
  CHECK(end - start == 5'000'000);
  CHECK(text_at(*spans, "/resourceSpans/0/scopeSpans/0/spans/0/attributes/0/value/stringValue") == "r-1");
  CHECK(text_at(*spans, "/resourceSpans/0/scopeSpans/0/spans/0/attributes/1/value/intValue") == "3");
  CHECK_FALSE(spans->at_pointer("/resourceSpans/0/scopeSpans/0/spans/0/parentSpanId"));

  auto const* metrics_request = find_path(requests, "/v1/metrics");
  REQUIRE(metrics_request != nullptr);
  auto const metrics = json::document::parse(metrics_request->body_);
  REQUIRE(metrics);
  REQUIRE(size_at(*metrics, "/resourceMetrics/0/scopeMetrics/0/metrics") == 2);
  CHECK(text_at(*metrics, "/resourceMetrics/0/scopeMetrics/0/metrics/0/name") == "engine.activity.duration");
  CHECK(text_at(*metrics, "/resourceMetrics/0/scopeMetrics/0/metrics/0/unit") == "ms");
  CHECK(int_at(*metrics, "/resourceMetrics/0/scopeMetrics/0/metrics/0/histogram/aggregationTemporality") == 2);
  CHECK(text_at(*metrics, "/resourceMetrics/0/scopeMetrics/0/metrics/0/histogram/dataPoints/0/count") == "2");
  CHECK(size_at(*metrics, "/resourceMetrics/0/scopeMetrics/0/metrics/0/histogram/dataPoints/0/bucketCounts") ==
        size_at(*metrics, "/resourceMetrics/0/scopeMetrics/0/metrics/0/histogram/dataPoints/0/explicitBounds") + 1);
  CHECK(text_at(*metrics, "/resourceMetrics/0/scopeMetrics/0/metrics/1/name") == "engine.daemon.connections");
  auto const monotonic = metrics->at_pointer("/resourceMetrics/0/scopeMetrics/0/metrics/1/sum/isMonotonic");
  REQUIRE(monotonic);
  CHECK(monotonic->get<bool>().value_or(true) == false);

  auto const* logs_request = find_path(requests, "/v1/logs");
  REQUIRE(logs_request != nullptr);
  auto const logs = json::document::parse(logs_request->body_);
  REQUIRE(logs);
  CHECK(int_at(*logs, "/resourceLogs/0/scopeLogs/0/logRecords/0/severityNumber") == 13);
  CHECK(text_at(*logs, "/resourceLogs/0/scopeLogs/0/logRecords/0/severityText") == "warn");
  CHECK(text_at(*logs, "/resourceLogs/0/scopeLogs/0/logRecords/0/body/stringValue") == "lease expired");
  CHECK(text_at(*logs, "/resourceLogs/0/scopeLogs/0/logRecords/0/traceId") == trace_hex);
  CHECK(text_at(*logs, "/resourceLogs/0/scopeLogs/0/logRecords/0/spanId") == "a0a1a2a3a4a5a6a7");
  CHECK(text_at(*logs, "/resourceLogs/0/scopeLogs/0/logRecords/0/attributes/0/key") == "component");
}

TEST_CASE("the exporter posts below the endpoint's base path", "[telemetry][otlp]") {
  fake_collector collector;
  auto           target = telemetry::parse_endpoint(collector.url() + "/otlp/", false);
  REQUIRE(target);
  auto exporter = telemetry::make_otlp_http_json(telemetry::otlp_options{.endpoint_ = *target, .service_name_ = "t"});
  telemetry::span const item{.name_ = "evaluation"};
  CHECK(exporter->export_spans(std::span{&item, 1}, std::chrono::steady_clock::now() + std::chrono::seconds{5}));
  auto const requests = collector.wait_for(1);
  REQUIRE(requests.size() == 1);
  CHECK(requests.front().path_ == "/otlp/v1/traces");
}

TEST_CASE("sums are cumulative across batches", "[telemetry][otlp]") {
  fake_collector collector;
  auto           target = telemetry::parse_endpoint(collector.url(), false);
  REQUIRE(target);
  auto exporter = telemetry::make_otlp_http_json(telemetry::otlp_options{.endpoint_ = *target, .service_name_ = "t"});
  telemetry::metric_point const point{.name_ = "engine.telemetry.dropped", .value_ = 2.0};
  auto const                    deadline = [] { return std::chrono::steady_clock::now() + std::chrono::seconds{5}; };
  CHECK(exporter->export_metrics(std::span{&point, 1}, deadline()));
  CHECK(exporter->export_metrics(std::span{&point, 1}, deadline()));
  auto const requests = collector.wait_for(2);
  REQUIRE(requests.size() == 2);
  auto const second = json::document::parse(requests.back().body_);
  REQUIRE(second);
  auto const total = second->at_pointer("/resourceMetrics/0/scopeMetrics/0/metrics/0/sum/dataPoints/0/asDouble");
  REQUIRE(total);
  CHECK(total->get<double>().value_or(0) == 4.0);
}

TEST_CASE("a failing collector is reported at most once a minute and never retried", "[telemetry][otlp]") {
  fake_collector           collector{500};
  std::vector<std::string> reports;
  auto                     target = telemetry::parse_endpoint(collector.url(), false);
  REQUIRE(target);
  auto exporter = telemetry::make_otlp_http_json(
      telemetry::otlp_options{.endpoint_ = *target, .service_name_ = "t", .diagnostic_ = [&](std::string_view message) {
                                reports.emplace_back(message);
                              }});
  telemetry::span const item{.name_ = "run"};
  auto const            deadline = [] { return std::chrono::steady_clock::now() + std::chrono::seconds{5}; };
  CHECK_FALSE(exporter->export_spans(std::span{&item, 1}, deadline()));
  CHECK_FALSE(exporter->export_spans(std::span{&item, 1}, deadline()));
  CHECK(collector.wait_for(2).size() == 2);
  REQUIRE(reports.size() == 1);
  CHECK(reports.front().contains("500"));
}

TEST_CASE("an unreachable collector fails the send without blocking past the deadline", "[telemetry][otlp]") {
  std::uint16_t port = 0;
  {
    fake_collector closed; // take a free port, then release it
    port = static_cast<std::uint16_t>(std::stoi(closed.url().substr(closed.url().rfind(':') + 1)));
  }
  auto target = telemetry::parse_endpoint(std::format("http://127.0.0.1:{}", port), false);
  REQUIRE(target);
  std::vector<std::string> reports;
  auto                     exporter = telemetry::make_otlp_http_json(
      telemetry::otlp_options{.endpoint_ = *target, .service_name_ = "t", .diagnostic_ = [&](std::string_view message) {
                                reports.emplace_back(message);
                              }});
  telemetry::log_record const item{.body_ = "x"};
  auto const                  started = std::chrono::steady_clock::now();
  CHECK_FALSE(exporter->export_logs(std::span{&item, 1}, started + std::chrono::seconds{2}));
  CHECK(std::chrono::steady_clock::now() - started < std::chrono::seconds{3});
  CHECK(reports.size() == 1);
}

TEST_CASE("without an endpoint nothing reaches the collector", "[telemetry][otlp]") {
  fake_collector collector;
  telemetry::install({});
  auto const active = telemetry::install_from(lookup_of({{"OTEL_SERVICE_NAME", "engine-test"}}), "centurion-workflow");
  CHECK(active == nullptr);
  telemetry::emit(telemetry::span{.name_ = "run"});
  telemetry::emit(telemetry::metric_point{.name_ = "engine.run.pickup_delay"});
  telemetry::emit(telemetry::log_record{.body_ = "nothing"});
  std::this_thread::sleep_for(std::chrono::milliseconds{200});
  CHECK(collector.connections() == 0);
}

TEST_CASE("a structured log record reaches the collector through the log sink, with its fields and its span",
          "[telemetry][otlp]") {
  namespace logging = centurion::engine::log;
  fake_collector collector;
  telemetry::install({});
  auto const active = telemetry::install_from(lookup_of({{"OTEL_EXPORTER_OTLP_ENDPOINT", collector.url()}}), "centurion-workflow",
                                              [](std::string_view /*message*/) {});
  REQUIRE(active != nullptr);
  logging::set_sink(telemetry::log_sink({}));
  logging::logger{"engine.workflow"}
      .in(telemetry::run_trace("01980000-0000-7000-8000-0000000000ab", "r-1"))
      .warn("evaluation lease not renewed", {{"run_id", "r-1"}, {"sequence", 4}});
  logging::set_sink({});
  REQUIRE(active->flush(std::chrono::seconds{10}));
  telemetry::install({});
  active->shutdown();

  auto const  requests     = collector.wait_for(1);
  auto const* logs_request = find_path(requests, "/v1/logs");
  REQUIRE(logs_request != nullptr);
  auto const logs = json::document::parse(logs_request->body_);
  REQUIRE(logs);
  auto const record = std::string{"/resourceLogs/0/scopeLogs/0/logRecords/0"};
  CHECK(int_at(*logs, record + "/severityNumber") == 13);
  CHECK(text_at(*logs, record + "/severityText") == "warn");
  CHECK(text_at(*logs, record + "/body/stringValue") == "evaluation lease not renewed");
  CHECK(text_at(*logs, record + "/attributes/0/key") == "component");
  CHECK(text_at(*logs, record + "/attributes/0/value/stringValue") == "engine.workflow");
  CHECK(text_at(*logs, record + "/attributes/1/key") == "run_id");
  CHECK(text_at(*logs, record + "/attributes/1/value/stringValue") == "r-1");
  CHECK(text_at(*logs, record + "/attributes/2/key") == "sequence");
  CHECK(text_at(*logs, record + "/attributes/2/value/intValue") == "4");
  CHECK(text_at(*logs, record + "/traceId") == "019800000000700080000000000000ab");
  CHECK(is_hex(text_at(*logs, record + "/spanId"), 16));
}

TEST_CASE("a gauge exports the latest value of its series, not a sum", "[telemetry][otlp]") {
  fake_collector collector;
  auto           target = telemetry::parse_endpoint(collector.url(), false);
  REQUIRE(target);
  auto             exporter = telemetry::make_otlp_http_json(telemetry::otlp_options{.endpoint_ = *target, .service_name_ = "t"});
  auto const       now      = std::chrono::system_clock::now();
  std::array const points{
      telemetry::metric_point{.name_       = "engine.runs.active",
                              .unit_       = "{run}",
                              .instrument_ = telemetry::instrument::gauge,
                              .value_      = 5.0,
                              .attributes_ = {{"status", std::string{"running"}}},
                              .time_       = now},
      telemetry::metric_point{.name_       = "engine.runs.active",
                              .unit_       = "{run}",
                              .instrument_ = telemetry::instrument::gauge,
                              .value_      = 2.0,
                              .attributes_ = {{"status", std::string{"running"}}},
                              .time_       = now + std::chrono::seconds{15}},
  };
  CHECK(exporter->export_metrics(points, std::chrono::steady_clock::now() + std::chrono::seconds{5}));
  auto const requests = collector.wait_for(1);
  REQUIRE(requests.size() == 1);
  auto const body = json::document::parse(requests.front().body_);
  REQUIRE(body);
  auto const* const prefix = "/resourceMetrics/0/scopeMetrics/0/metrics/0";
  CHECK(text_at(*body, std::format("{}/name", prefix)) == "engine.runs.active");
  CHECK(size_at(*body, std::format("{}/gauge/dataPoints", prefix)) == 1);
  auto const value = body->at_pointer(std::format("{}/gauge/dataPoints/0/asDouble", prefix));
  REQUIRE(value);
  CHECK(value->get<double>().value_or(0) == 2.0);
  CHECK_FALSE(body->at_pointer(std::format("{}/sum", prefix)));
  CHECK_FALSE(body->at_pointer(std::format("{}/gauge/aggregationTemporality", prefix)));
}
