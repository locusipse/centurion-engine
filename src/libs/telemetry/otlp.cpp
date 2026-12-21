/// @file
/// @brief The OTLP/HTTP JSON exporter: endpoint parsing and the loopback rule, OTLP JSON encoding, cumulative metric
/// series, and a minimal HTTP/1.1 POST over a plain TCP socket.
module;

#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

module centurion.engine.telemetry;

import std;
import centurion.engine.json;

namespace centurion::engine::telemetry {

namespace {

using steady = std::chrono::steady_clock;

constexpr std::size_t max_series      = 2048;
constexpr auto        report_interval = std::chrono::minutes{1};

// Upper bounds of the histogram buckets, in the instrument's unit (milliseconds for durations).
constexpr std::array<double, 15> bucket_bounds{0, 1, 2, 5, 10, 25, 50, 100, 250, 500, 1000, 2500, 5000, 10000, 60000};

auto lowercase(std::string_view text) -> std::string {
  std::string result{text};
  std::ranges::transform(result, result.begin(), [](unsigned char letter) { return static_cast<char>(std::tolower(letter)); });
  return result;
}

auto ipv4_loopback(std::string const& host) -> bool {
  in_addr address{};
  if (::inet_pton(AF_INET, host.c_str(), &address) != 1) {
    return false;
  }
  return (ntohl(address.s_addr) >> 24U) == 127U;
}

auto ipv6_loopback(std::string const& host) -> bool {
  in6_addr address{};
  if (::inet_pton(AF_INET6, host.c_str(), &address) != 1) {
    return false;
  }
  in6_addr const loopback = IN6ADDR_LOOPBACK_INIT;
  return std::memcmp(&address, &loopback, sizeof(address)) == 0;
}

auto loopback_address(sockaddr const* address) -> bool {
  if (address->sa_family == AF_INET) {
    sockaddr_in ipv4{};
    std::memcpy(&ipv4, address, sizeof(ipv4));
    return (ntohl(ipv4.sin_addr.s_addr) >> 24U) == 127U;
  }
  if (address->sa_family == AF_INET6) {
    sockaddr_in6 ipv6{};
    std::memcpy(&ipv6, address, sizeof(ipv6));
    in6_addr const loopback = IN6ADDR_LOOPBACK_INIT;
    return std::memcmp(&ipv6.sin6_addr, &loopback, sizeof(loopback)) == 0;
  }
  return false;
}

auto hex(std::span<std::uint8_t const> bytes) -> std::string {
  constexpr std::string_view digits = "0123456789abcdef";
  std::string                text;
  text.reserve(bytes.size() * 2);
  for (auto const byte : bytes) {
    text.push_back(digits[byte >> 4U]);
    text.push_back(digits[byte & 0x0FU]);
  }
  return text;
}

auto unix_nanos(std::chrono::system_clock::time_point time) -> std::string {
  auto const nanos = std::chrono::duration_cast<std::chrono::nanoseconds>(time.time_since_epoch()).count();
  return std::to_string(nanos < 0 ? 0 : nanos);
}

auto severity_number(severity level) -> int {
  switch (level) {
  case severity::trace:
    return 1;
  case severity::debug:
    return 5;
  case severity::info:
    return 9;
  case severity::warn:
    return 13;
  case severity::error:
    return 17;
  case severity::critical:
    return 21;
  }
  return 0;
}

auto severity_text(severity level) -> std::string_view {
  switch (level) {
  case severity::trace:
    return "trace";
  case severity::debug:
    return "debug";
  case severity::info:
    return "info";
  case severity::warn:
    return "warn";
  case severity::error:
    return "error";
  case severity::critical:
    return "critical";
  }
  return "";
}

auto write_attribute_value(json::writer& out, attribute_value const& value) -> void {
  out.begin_object();
  std::visit(
      [&](auto const& held) {
        using held_type = std::remove_cvref_t<decltype(held)>;
        if constexpr (std::same_as<held_type, std::string>) {
          out.key("stringValue").value(std::string_view{held});
        } else if constexpr (std::same_as<held_type, bool>) {
          out.key("boolValue").value(held);
        } else if constexpr (std::same_as<held_type, std::int64_t>) {
          out.key("intValue").value(std::to_string(held));
        } else {
          if (std::isfinite(held)) {
            out.key("doubleValue").value(held);
          } else {
            out.key("stringValue").value(std::to_string(held));
          }
        }
      },
      value);
  out.end_object();
}

auto write_attributes(json::writer& out, attributes const& items) -> void {
  out.key("attributes").begin_array();
  for (auto const& item : items) {
    out.begin_object().key("key").value(std::string_view{item.key_}).key("value");
    write_attribute_value(out, item.value_);
    out.end_object();
  }
  out.end_array();
}

// The key that identifies a metric series: its name and its attributes in order.
auto series_key(metric_point const& point) -> std::string {
  auto key = point.name_;
  for (auto const& item : point.attributes_) {
    key.push_back('\x1f');
    key += item.key_;
    key.push_back('=');
    std::visit(
        [&](auto const& held) {
          using held_type = std::remove_cvref_t<decltype(held)>;
          if constexpr (std::same_as<held_type, std::string>) {
            key += 's';
            key += held;
          } else {
            key += std::format("v{}", held);
          }
        },
        item.value_);
  }
  return key;
}

// One cumulative metric series.
struct series {
  std::string                                         name_;
  std::string                                         unit_;
  instrument                                          instrument_{};
  attributes                                          attributes_;
  std::chrono::system_clock::time_point               start_;
  std::chrono::system_clock::time_point               last_;
  double                                              sum_{};
  std::uint64_t                                       count_{};
  double                                              min_{};
  double                                              max_{};
  std::array<std::uint64_t, bucket_bounds.size() + 1> buckets_{};

  auto add(metric_point const& point) -> void {
    if (instrument_ == instrument::gauge) {
      // The last value wins; a point measured earlier than the one held does not replace it.
      if (point.time_ >= last_) {
        sum_ = point.value_;
      }
      last_ = std::max(last_, point.time_);
      return;
    }
    last_ = std::max(last_, point.time_);
    if (instrument_ != instrument::histogram) {
      sum_ += instrument_ == instrument::counter ? std::max(point.value_, 0.0) : point.value_;
      return;
    }
    min_ = count_ == 0 ? point.value_ : std::min(min_, point.value_);
    max_ = count_ == 0 ? point.value_ : std::max(max_, point.value_);
    ++count_;
    sum_ += point.value_;
    auto const bucket = static_cast<std::size_t>(std::ranges::lower_bound(bucket_bounds, point.value_) - bucket_bounds.begin());
    ++buckets_.at(bucket);
  }
};

auto write_resource(json::writer& out, otlp_options const& options) -> void {
  out.key("resource").begin_object();
  attributes resource{attribute{.key_ = "service.name", .value_ = options.service_name_}};
  resource.insert(resource.end(), options.resource_.begin(), options.resource_.end());
  write_attributes(out, resource);
  out.end_object();
}

auto write_scope(json::writer& out) -> void {
  out.key("scope").begin_object().key("name").value("centurion.engine").end_object();
}

// A connected socket, closed on destruction.
class socket_handle {
  int _descriptor{-1};

public:
  explicit socket_handle(int descriptor) : _descriptor(descriptor) {
  }
  socket_handle(socket_handle const&)                    = delete;
  auto operator=(socket_handle const&) -> socket_handle& = delete;
  socket_handle(socket_handle&& other) noexcept : _descriptor(std::exchange(other._descriptor, -1)) {
  }
  auto operator=(socket_handle&& other) noexcept -> socket_handle& {
    std::swap(_descriptor, other._descriptor);
    return *this;
  }
  ~socket_handle() {
    if (_descriptor >= 0) {
      ::close(_descriptor);
    }
  }
  [[nodiscard]] auto get() const -> int {
    return _descriptor;
  }
};

auto remaining_ms(steady::time_point deadline) -> int {
  auto const left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - steady::now()).count();
  return left <= 0 ? 0 : static_cast<int>(std::min<long long>(left, 60'000));
}

auto wait_for(int descriptor, short events, steady::time_point deadline) -> bool {
  while (true) {
    pollfd     waiting{.fd = descriptor, .events = events, .revents = 0};
    auto const ready = ::poll(&waiting, 1, remaining_ms(deadline));
    if (ready > 0) {
      return true;
    }
    if (ready == 0 || errno != EINTR) {
      return false;
    }
  }
}

auto connect_to(endpoint const& target, bool allow_remote, steady::time_point deadline)
    -> std::expected<socket_handle, std::string> {
  addrinfo hints{};
  hints.ai_family   = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  addrinfo*  found  = nullptr;
  auto const port   = std::to_string(target.port_);
  if (auto const failed = ::getaddrinfo(target.host_.c_str(), port.c_str(), &hints, &found); failed != 0) {
    return std::unexpected(std::format("cannot resolve {}: {}", target.host_, ::gai_strerror(failed)));
  }
  std::unique_ptr<addrinfo, decltype(&::freeaddrinfo)> const owned{found, &::freeaddrinfo};
  std::string                                                last_failure = std::format("{} has no usable address", target.host_);
  for (auto const* candidate = found; candidate != nullptr; candidate = candidate->ai_next) {
    if (!allow_remote && !loopback_address(candidate->ai_addr)) {
      last_failure = std::format("{} resolved to an address that is not loopback", target.host_);
      continue;
    }
    socket_handle handle{::socket(candidate->ai_family, candidate->ai_socktype, candidate->ai_protocol)};
    if (handle.get() < 0) {
      last_failure = std::format("socket: {}", std::strerror(errno));
      continue;
    }
#ifdef SO_NOSIGPIPE
    int const on = 1;
    ::setsockopt(handle.get(), SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
#endif
    ::fcntl(handle.get(), F_SETFL, ::fcntl(handle.get(), F_GETFL) | O_NONBLOCK);
    if (::connect(handle.get(), candidate->ai_addr, candidate->ai_addrlen) == 0) {
      return handle;
    }
    if (errno != EINPROGRESS) {
      last_failure = std::format("connect: {}", std::strerror(errno));
      continue;
    }
    if (!wait_for(handle.get(), POLLOUT, deadline)) {
      last_failure = "connect timed out";
      continue;
    }
    int       failure = 0;
    socklen_t length  = sizeof(failure);
    ::getsockopt(handle.get(), SOL_SOCKET, SO_ERROR, &failure, &length);
    if (failure != 0) {
      last_failure = std::format("connect: {}", std::strerror(failure));
      continue;
    }
    return handle;
  }
  return std::unexpected(last_failure);
}

// Posts @p body and returns the response's status code.
auto post(endpoint const& target, bool allow_remote, std::string_view path, std::string_view body, steady::time_point deadline)
    -> std::expected<int, std::string> {
  auto connection = connect_to(target, allow_remote, deadline);
  if (!connection) {
    return std::unexpected(connection.error());
  }
  auto const host    = target.host_.find(':') == std::string::npos ? target.host_ : std::format("[{}]", target.host_);
  auto const request = std::format("POST {}{} HTTP/1.1\r\nHost: {}:{}\r\nContent-Type: application/json\r\nContent-Length: {}\r\n"
                                   "Connection: close\r\n\r\n",
                                   target.base_path_, path, host, target.port_, body.size());
  for (auto const part : {std::string_view{request}, body}) {
    std::size_t sent = 0;
    while (sent < part.size()) {
#ifdef MSG_NOSIGNAL
      constexpr int flags = MSG_NOSIGNAL;
#else
      constexpr int flags = 0;
#endif
      auto const written = ::send(connection->get(), part.data() + sent, part.size() - sent, flags);
      if (written > 0) {
        sent += static_cast<std::size_t>(written);
        continue;
      }
      if (written < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
        if (!wait_for(connection->get(), POLLOUT, deadline)) {
          return std::unexpected("send timed out");
        }
        continue;
      }
      return std::unexpected(std::format("send: {}", std::strerror(errno)));
    }
  }
  std::string           response;
  std::array<char, 512> buffer{};
  while (response.find("\r\n") == std::string::npos) {
    if (!wait_for(connection->get(), POLLIN, deadline)) {
      return std::unexpected("no response in time");
    }
    auto const received = ::recv(connection->get(), buffer.data(), buffer.size(), 0);
    if (received > 0) {
      response.append(buffer.data(), static_cast<std::size_t>(received));
      continue;
    }
    if (received < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
      continue;
    }
    return std::unexpected("the collector closed the connection without a response");
  }
  // "HTTP/1.1 200 OK"
  auto const space  = response.find(' ');
  int        status = 0;
  if (space == std::string::npos ||
      std::from_chars(response.data() + space + 1, response.data() + response.size(), status).ec != std::errc{}) {
    return std::unexpected("malformed response status line");
  }
  return status;
}

class otlp_http_json final : public exporter {
  otlp_options                                _options;
  std::unordered_map<std::string, series>     _series;
  std::optional<steady::time_point>           _last_report;
  std::chrono::system_clock::time_point const _start{std::chrono::system_clock::now()};

  auto report(std::string_view what) -> void {
    auto const now = steady::now();
    if (_last_report && now - *_last_report < report_interval) {
      return;
    }
    _last_report       = now;
    auto const message = std::format("telemetry: {}", what);
    if (_options.diagnostic_) {
      _options.diagnostic_(message);
    } else {
      std::cerr << message << '\n';
    }
  }

  auto send(std::string_view path, std::expected<std::string, json::error> body, steady::time_point deadline) -> bool {
    if (!body) {
      report(std::format("cannot encode a batch for {}: {}", path, body.error().message()));
      return false;
    }
    auto const status = post(_options.endpoint_, _options.allow_remote_, path, *body, deadline);
    if (!status) {
      report(std::format("POST {} failed: {}", path, status.error()));
      return false;
    }
    if (*status < 200 || *status > 299) {
      report(std::format("POST {} answered {}", path, *status));
      return false;
    }
    return true;
  }

  auto write_metric(json::writer& out, std::vector<series const*> const& group) -> void {
    auto const& first = *group.front();
    out.begin_object().key("name").value(std::string_view{first.name_});
    if (!first.unit_.empty()) {
      out.key("unit").value(std::string_view{first.unit_});
    }
    auto const gauge = first.instrument_ == instrument::gauge;
    out.key(gauge ? "gauge" : (first.instrument_ == instrument::histogram ? "histogram" : "sum")).begin_object();
    if (!gauge) {
      out.key("aggregationTemporality").value(2); // cumulative
    }
    if (first.instrument_ == instrument::counter || first.instrument_ == instrument::up_down_counter) {
      out.key("isMonotonic").value(first.instrument_ == instrument::counter);
    }
    out.key("dataPoints").begin_array();
    for (auto const* each : group) {
      out.begin_object();
      write_attributes(out, each->attributes_);
      if (!gauge) {
        out.key("startTimeUnixNano").value(unix_nanos(each->start_));
      }
      out.key("timeUnixNano").value(unix_nanos(each->last_));
      if (each->instrument_ == instrument::histogram) {
        out.key("count").value(std::to_string(each->count_));
        out.key("sum").value(each->sum_);
        out.key("min").value(each->min_);
        out.key("max").value(each->max_);
        out.key("bucketCounts").begin_array();
        for (auto const count : each->buckets_) {
          out.value(std::to_string(count));
        }
        out.end_array();
        out.key("explicitBounds").begin_array();
        for (auto const bound : bucket_bounds) {
          out.value(bound);
        }
        out.end_array();
      } else {
        out.key("asDouble").value(each->sum_);
      }
      out.end_object();
    }
    out.end_array().end_object().end_object();
  }

public:
  explicit otlp_http_json(otlp_options options) : _options(std::move(options)) {
  }

  auto export_spans(std::span<span const> batch, steady::time_point deadline) -> bool override {
    json::writer out;
    out.begin_object().key("resourceSpans").begin_array().begin_object();
    write_resource(out, _options);
    out.key("scopeSpans").begin_array().begin_object();
    write_scope(out);
    out.key("spans").begin_array();
    for (auto const& item : batch) {
      out.begin_object();
      out.key("traceId").value(hex(item.trace_id_));
      out.key("spanId").value(hex(item.span_id_));
      if (item.parent_span_id_) {
        out.key("parentSpanId").value(hex(*item.parent_span_id_));
      }
      out.key("name").value(std::string_view{item.name_});
      out.key("kind").value(static_cast<int>(item.kind_) + 1);
      out.key("startTimeUnixNano").value(unix_nanos(item.start_));
      out.key("endTimeUnixNano").value(unix_nanos(item.end_));
      write_attributes(out, item.attributes_);
      if (!item.events_.empty()) {
        out.key("events").begin_array();
        for (auto const& each : item.events_) {
          out.begin_object().key("timeUnixNano").value(unix_nanos(each.time_)).key("name").value(std::string_view{each.name_});
          write_attributes(out, each.attributes_);
          out.end_object();
        }
        out.end_array();
      }
      if (!item.links_.empty()) {
        out.key("links").begin_array();
        for (auto const& link : item.links_) {
          out.begin_object().key("traceId").value(hex(link.trace_id_)).key("spanId").value(hex(link.span_id_));
          write_attributes(out, link.attributes_);
          out.end_object();
        }
        out.end_array();
      }
      out.key("status").begin_object().key("code").value(static_cast<int>(item.status_)).end_object();
      out.end_object();
    }
    out.end_array().end_object().end_array().end_object().end_array().end_object();
    return send("/v1/traces", out.finish(), deadline);
  }

  auto export_metrics(std::span<metric_point const> batch, steady::time_point deadline) -> bool override {
    std::vector<std::string> touched;
    auto                     overflow = false;
    for (auto const& point : batch) {
      auto key   = series_key(point);
      auto found = _series.find(key);
      if (found == _series.end()) {
        if (_series.size() >= max_series) {
          overflow = true;
          continue;
        }
        found = _series
                    .emplace(key, series{.name_       = point.name_,
                                         .unit_       = point.unit_,
                                         .instrument_ = point.instrument_,
                                         .attributes_ = point.attributes_,
                                         .start_      = _start,
                                         .last_       = point.time_})
                    .first;
      }
      found->second.add(point);
      if (std::ranges::find(touched, key) == touched.end()) {
        touched.push_back(std::move(key));
      }
    }
    if (overflow) {
      report(std::format("more than {} metric series; points of new series are discarded", max_series));
    }
    if (touched.empty()) {
      return true;
    }
    // Group the touched series by name, in first-seen order.
    std::vector<std::vector<series const*>> groups;
    for (auto const& key : touched) {
      auto const& each  = _series.at(key);
      auto        group = std::ranges::find_if(groups, [&](auto const& candidate) {
        return candidate.front()->name_ == each.name_ && candidate.front()->instrument_ == each.instrument_;
      });
      if (group == groups.end()) {
        groups.push_back({&each});
      } else {
        group->push_back(&each);
      }
    }
    json::writer out;
    out.begin_object().key("resourceMetrics").begin_array().begin_object();
    write_resource(out, _options);
    out.key("scopeMetrics").begin_array().begin_object();
    write_scope(out);
    out.key("metrics").begin_array();
    for (auto const& group : groups) {
      write_metric(out, group);
    }
    out.end_array().end_object().end_array().end_object().end_array().end_object();
    return send("/v1/metrics", out.finish(), deadline);
  }

  auto export_logs(std::span<log_record const> batch, steady::time_point deadline) -> bool override {
    json::writer out;
    out.begin_object().key("resourceLogs").begin_array().begin_object();
    write_resource(out, _options);
    out.key("scopeLogs").begin_array().begin_object();
    write_scope(out);
    out.key("logRecords").begin_array();
    for (auto const& item : batch) {
      out.begin_object();
      out.key("timeUnixNano").value(unix_nanos(item.time_));
      out.key("observedTimeUnixNano").value(unix_nanos(item.time_));
      out.key("severityNumber").value(severity_number(item.severity_));
      out.key("severityText").value(severity_text(item.severity_));
      out.key("body").begin_object().key("stringValue").value(std::string_view{item.body_}).end_object();
      write_attributes(out, item.attributes_);
      if (item.trace_id_) {
        out.key("traceId").value(hex(*item.trace_id_));
      }
      if (item.span_id_) {
        out.key("spanId").value(hex(*item.span_id_));
      }
      out.end_object();
    }
    out.end_array().end_object().end_array().end_object().end_array().end_object();
    return send("/v1/logs", out.finish(), deadline);
  }
};

} // namespace

auto endpoint::loopback() const -> bool {
  return lowercase(host_) == "localhost" || ipv4_loopback(host_) || ipv6_loopback(host_);
}

auto parse_endpoint(std::string_view url, bool allow_remote) -> std::expected<endpoint, error> {
  auto const malformed = [&](std::string_view why) {
    return std::unexpected(error{error_code::malformed_endpoint, std::format("'{}': {}", url, why)});
  };
  auto const scheme_end = url.find("://");
  if (scheme_end == std::string_view::npos) {
    return malformed("expected http://host[:port][/path]");
  }
  auto const scheme = lowercase(url.substr(0, scheme_end));
  if (scheme == "https") {
    return std::unexpected(error{error_code::tls_unsupported, std::format("'{}': https is not supported (no TLS)", url)});
  }
  if (scheme != "http") {
    return malformed("the scheme must be http");
  }
  auto rest = url.substr(scheme_end + 3);
  if (rest.find_first_of("?#@") != std::string_view::npos) {
    return malformed("credentials, a query or a fragment are not supported");
  }
  auto const       path_start = rest.find('/');
  auto             authority  = rest.substr(0, path_start);
  auto             path       = path_start == std::string_view::npos ? std::string_view{} : rest.substr(path_start);
  endpoint         result;
  std::string_view port_text;
  if (authority.starts_with('[')) {
    auto const close = authority.find(']');
    if (close == std::string_view::npos) {
      return malformed("unclosed '[' in the host");
    }
    result.host_     = std::string{authority.substr(1, close - 1)};
    auto const after = authority.substr(close + 1);
    if (!after.empty()) {
      if (!after.starts_with(':')) {
        return malformed("unexpected text after the host");
      }
      port_text = after.substr(1);
    }
  } else {
    auto const colon = authority.find(':');
    result.host_     = std::string{authority.substr(0, colon)};
    if (colon != std::string_view::npos) {
      port_text = authority.substr(colon + 1);
    }
  }
  if (result.host_.empty()) {
    return malformed("no host");
  }
  if (result.host_.find(':') != std::string::npos && !authority.starts_with('[')) {
    return malformed("an IPv6 host must be in brackets");
  }
  if (!port_text.empty() || (authority.ends_with(':'))) {
    unsigned   port   = 0;
    auto const parsed = std::from_chars(port_text.data(), port_text.data() + port_text.size(), port);
    if (port_text.empty() || parsed.ec != std::errc{} || parsed.ptr != port_text.data() + port_text.size() || port == 0 ||
        port > 65535) {
      return malformed("the port must be a number from 1 to 65535");
    }
    result.port_ = static_cast<std::uint16_t>(port);
  }
  while (path.ends_with('/')) {
    path.remove_suffix(1);
  }
  result.base_path_ = std::string{path};
  if (!allow_remote && !result.loopback()) {
    return std::unexpected(
        error{error_code::remote_refused, std::format("'{}': {} is not loopback; set CENTURION_OTLP_ALLOW_REMOTE=1 to send there "
                                                      "(the exporter has no TLS)",
                                                      url, result.host_)});
  }
  return result;
}

auto make_otlp_http_json(otlp_options options) -> std::unique_ptr<exporter> {
  return std::make_unique<otlp_http_json>(std::move(options));
}

} // namespace centurion::engine::telemetry
