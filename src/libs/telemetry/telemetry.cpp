/// @file
/// @brief The batching pipeline, the process-wide installation, and reading the exporter settings.
module;

#include <cstdlib>

module centurion.engine.telemetry;

import std;
import centurion.engine.crypto;
import centurion.engine.log;

namespace centurion::engine::telemetry {

namespace {

using steady = std::chrono::steady_clock;

// One signal's bounded queue and the time its oldest waiting item arrived.
template <typename Item> struct queue {
  std::deque<Item>                  items_;
  std::optional<steady::time_point> first_;
};

} // namespace

/// A pipeline's queues, its background thread and the state they share under one mutex.
struct pipeline::state {
  std::unique_ptr<exporter> target_;  ///< Receives the batches.
  batch_options             options_; ///< How to batch.

  mutable std::mutex                mutex_;             ///< Guards everything below except `dropped_`.
  std::condition_variable           wake_;              ///< Wakes the background thread.
  std::condition_variable           flushed_;           ///< Signals a completed flush.
  queue<span>                       spans_;             ///< Queued spans.
  queue<metric_point>               metrics_;           ///< Queued metric points.
  queue<log_record>                 logs_;              ///< Queued log records.
  std::uint64_t                     flush_requested_{}; ///< The last flush generation asked for.
  std::uint64_t                     flush_completed_{}; ///< The last flush generation done.
  bool                              stopping_{};        ///< Shutdown has begun.
  bool                              stopped_{};         ///< The thread has finished.
  std::optional<steady::time_point> stop_deadline_;     ///< When shutdown stops sending.

  std::atomic<std::uint64_t> dropped_{};          ///< Items dropped by full queues.
  std::uint64_t              dropped_reported_{}; ///< How many of them were reported; background thread only.
  std::thread                thread_;             ///< The background thread.

  /// Queues @p item, dropping the oldest when the queue is full.
  /// @tparam Item The signal's item type.
  /// @param into The signal's queue.
  /// @param item The item.
  template <typename Item> auto push(queue<Item>& into, Item item) -> void {
    {
      std::scoped_lock const lock{mutex_};
      if (stopping_) {
        return;
      }
      if (into.items_.size() >= options_.max_queue_) {
        into.items_.pop_front();
        dropped_.fetch_add(1, std::memory_order_relaxed);
      }
      // The thread wakes for an item that starts a queue (it sets a new age deadline) or fills a batch.
      auto const starts = into.items_.empty();
      if (starts) {
        into.first_ = steady::now();
      }
      into.items_.push_back(std::move(item));
      if (!starts && into.items_.size() < options_.max_batch_) {
        return;
      }
    }
    wake_.notify_one();
  }

  /// Under the lock: whether @p from has a batch due now.
  /// @tparam Item The signal's item type.
  /// @param from The signal's queue.
  /// @param now The current time.
  /// @param force Whether anything queued is due (a flush or shutdown).
  /// @return Whether a batch is due.
  template <typename Item> [[nodiscard]] auto due(queue<Item> const& from, steady::time_point now, bool force) const -> bool {
    if (from.items_.empty()) {
      return false;
    }
    return force || from.items_.size() >= options_.max_batch_ || (from.first_ && now >= *from.first_ + options_.max_delay_);
  }

  /// Under the lock: takes up to one batch from @p from.
  /// @tparam Item The signal's item type.
  /// @param from The signal's queue.
  /// @return The batch.
  template <typename Item> auto take(queue<Item>& from) -> std::vector<Item> {
    auto const        count = std::min(from.items_.size(), options_.max_batch_);
    std::vector<Item> batch;
    batch.reserve(count);
    for (std::size_t index = 0; index < count; ++index) {
      batch.push_back(std::move(from.items_.front()));
      from.items_.pop_front();
    }
    if (from.items_.empty()) {
      from.first_.reset();
    }
    return batch;
  }

  /// Under the lock: the earliest time a queue becomes due by age.
  /// @return That time, or empty when every queue is empty.
  [[nodiscard]] auto next_due() const -> std::optional<steady::time_point> {
    std::optional<steady::time_point> earliest;
    auto const                        consider = [&](std::optional<steady::time_point> first) {
      if (first) {
        auto const at = *first + options_.max_delay_;
        earliest      = earliest ? std::min(*earliest, at) : at;
      }
    };
    consider(spans_.first_);
    consider(metrics_.first_);
    consider(logs_.first_);
    return earliest;
  }

  /// The deadline of one send: the export timeout, cut short by shutdown's.
  /// @return The deadline.
  [[nodiscard]] auto send_deadline() const -> steady::time_point {
    auto const deadline = steady::now() + options_.export_timeout_;
    return stop_deadline_ ? std::min(deadline, *stop_deadline_) : deadline;
  }

  /// Appends the count dropped since the last report to a metrics batch, when it grew.
  /// @param batch The metrics batch.
  auto add_dropped(std::vector<metric_point>& batch) -> void {
    auto const total = dropped_.load(std::memory_order_relaxed);
    if (total == dropped_reported_) {
      return;
    }
    batch.push_back(metric_point{.name_       = std::string{dropped_metric},
                                 .unit_       = "{item}",
                                 .instrument_ = instrument::counter,
                                 .value_      = static_cast<double>(total - dropped_reported_),
                                 .attributes_ = {},
                                 .time_       = std::chrono::system_clock::now()});
    dropped_reported_ = total;
  }

  /// The background thread's loop: sends due batches until shutdown.
  auto run() -> void {
    std::unique_lock lock{mutex_};
    while (true) {
      auto const force   = stopping_ || flush_requested_ > flush_completed_;
      auto const now     = steady::now();
      auto const ready   = due(spans_, now, force) || due(metrics_, now, force) || due(logs_, now, force);
      auto const dropped = dropped_.load(std::memory_order_relaxed) != dropped_reported_;
      if (!ready && !(force && dropped)) {
        if (force) {
          flush_completed_ = flush_requested_;
          flushed_.notify_all();
          if (stopping_) {
            stopped_ = true;
            return;
          }
          continue;
        }
        if (auto const at = next_due()) {
          wake_.wait_until(lock, *at);
        } else {
          wake_.wait(lock);
        }
        continue;
      }
      auto       spans     = due(spans_, now, force) ? take(spans_) : std::vector<span>{};
      auto       metrics   = due(metrics_, now, force) ? take(metrics_) : std::vector<metric_point>{};
      auto       logs      = due(logs_, now, force) ? take(logs_) : std::vector<log_record>{};
      auto const past_stop = stop_deadline_ && steady::now() >= *stop_deadline_;
      lock.unlock();
      if (!metrics.empty() || force || dropped) {
        add_dropped(metrics);
      }
      if (!past_stop) {
        if (!spans.empty()) {
          target_->export_spans(spans, send_deadline());
        }
        if (!metrics.empty()) {
          target_->export_metrics(metrics, send_deadline());
        }
        if (!logs.empty()) {
          target_->export_logs(logs, send_deadline());
        }
      }
      lock.lock();
      if (past_stop) {
        // Out of shutdown time: discard what is left.
        spans_   = {};
        metrics_ = {};
        logs_    = {};
      }
    }
  }
};

pipeline::pipeline(std::unique_ptr<exporter> target, batch_options options) : _state(std::make_unique<state>()) {
  _state->target_  = std::move(target);
  _state->options_ = options;
  if (_state->options_.max_batch_ == 0) {
    _state->options_.max_batch_ = 1;
  }
  if (_state->options_.max_queue_ == 0) {
    _state->options_.max_queue_ = 1;
  }
  _state->thread_ = std::thread([state = _state.get()] { state->run(); });
}

pipeline::~pipeline() {
  shutdown();
}

auto pipeline::submit(span item) -> void {
  _state->push(_state->spans_, std::move(item));
}

auto pipeline::submit(metric_point item) -> void {
  _state->push(_state->metrics_, std::move(item));
}

auto pipeline::submit(log_record item) -> void {
  _state->push(_state->logs_, std::move(item));
}

auto pipeline::flush(std::chrono::milliseconds timeout) -> bool {
  std::unique_lock lock{_state->mutex_};
  if (_state->stopped_) {
    return true;
  }
  auto const generation = ++_state->flush_requested_;
  _state->wake_.notify_one();
  return _state->flushed_.wait_for(lock, timeout, [&] { return _state->flush_completed_ >= generation || _state->stopped_; });
}

auto pipeline::shutdown() -> void {
  {
    std::scoped_lock const lock{_state->mutex_};
    if (!_state->stopping_) {
      _state->stopping_      = true;
      _state->stop_deadline_ = steady::now() + _state->options_.shutdown_timeout_;
    }
  }
  _state->wake_.notify_one();
  if (_state->thread_.joinable()) {
    _state->thread_.join();
  }
}

auto pipeline::dropped() const -> std::uint64_t {
  return _state->dropped_.load(std::memory_order_relaxed);
}

namespace {

// The process's pipeline. `active_flag` lets `emit` return without a lock when nothing is installed.
std::atomic<bool>         active_flag{false};
std::mutex                active_mutex;
std::shared_ptr<pipeline> active_pipeline;

auto current() -> std::shared_ptr<pipeline> {
  if (!active_flag.load(std::memory_order_acquire)) {
    return {};
  }
  std::scoped_lock const lock{active_mutex};
  return active_pipeline;
}

auto label_character(char letter, bool first) -> bool {
  auto const alphanumeric =
      (letter >= '0' && letter <= '9') || (letter >= 'a' && letter <= 'z') || (letter >= 'A' && letter <= 'Z');
  return alphanumeric ||
         (!first && (letter == '.' || letter == '_' || letter == '@' || letter == '/' || letter == ':' || letter == '-'));
}

auto label_value_matches(std::string_view value) -> bool {
  if (value.empty() || value.size() > 64) {
    return false;
  }
  for (std::size_t index = 0; index < value.size(); ++index) {
    if (!label_character(value[index], index == 0)) {
      return false;
    }
  }
  return true;
}

// What the guard remembers about one label of one metric.
struct guarded_label {
  std::set<std::string, std::less<>> admitted_;
  std::unordered_set<std::size_t>    replaced_;
};

constexpr std::size_t replaced_memory = 1024;

std::mutex                                        guard_mutex;
std::map<std::string, guarded_label, std::less<>> guard_state;

auto lowercase(std::string_view text) -> std::string {
  std::string result{text};
  std::ranges::transform(result, result.begin(), [](unsigned char letter) { return static_cast<char>(std::tolower(letter)); });
  return result;
}

auto trimmed(std::optional<std::string> value) -> std::string {
  if (!value) {
    return {};
  }
  auto const first = value->find_first_not_of(" \t");
  if (first == std::string::npos) {
    return {};
  }
  auto const last = value->find_last_not_of(" \t");
  return value->substr(first, last - first + 1);
}

auto to_stderr(std::string_view message) -> void {
  std::cerr << message << '\n';
}

} // namespace

auto install(std::shared_ptr<pipeline> active) -> void {
  std::shared_ptr<pipeline> previous;
  {
    std::scoped_lock const lock{active_mutex};
    previous = std::exchange(active_pipeline, std::move(active));
    active_flag.store(active_pipeline != nullptr, std::memory_order_release);
  }
}

auto installed() noexcept -> bool {
  return active_flag.load(std::memory_order_acquire);
}

auto emit(span item) -> void {
  if (auto const target = current()) {
    target->submit(std::move(item));
  }
}

auto emit(metric_point item) -> void {
  if (auto const target = current()) {
    target->submit(std::move(item));
  }
}

auto emit(log_record item) -> void {
  if (auto const target = current()) {
    target->submit(std::move(item));
  }
}

namespace {

// The value of one hex digit, or none.
auto hex_digit(char digit) noexcept -> std::optional<std::uint8_t> {
  if (digit >= '0' && digit <= '9') {
    return static_cast<std::uint8_t>(digit - '0');
  }
  if (digit >= 'a' && digit <= 'f') {
    return static_cast<std::uint8_t>(digit - 'a' + 10);
  }
  if (digit >= 'A' && digit <= 'F') {
    return static_cast<std::uint8_t>(digit - 'A' + 10);
  }
  return std::nullopt;
}

// Fills @p into from the leading bytes of @p hex, which holds at least twice as many hex digits.
template <std::size_t Size> auto from_hex(std::string_view hex, std::array<std::uint8_t, Size>& into) -> bool {
  if (hex.size() < Size * 2) {
    return false;
  }
  for (std::size_t index = 0; index < Size; ++index) {
    auto const high = hex_digit(hex[index * 2]);
    auto const low  = hex_digit(hex[(index * 2) + 1]);
    if (!high || !low) {
      return false;
    }
    into.at(index) = static_cast<std::uint8_t>((*high << 4U) | *low);
  }
  return true;
}

} // namespace

auto bounded_label(std::string_view metric, std::string_view label, std::string_view value) -> std::string {
  auto const matches = label_value_matches(value);
  auto       counted = false;
  {
    std::scoped_lock const lock{guard_mutex};
    auto&                  held = guard_state[std::format("{}\n{}", metric, label)];
    if (matches && (held.admitted_.contains(value) || held.admitted_.size() < label_value_limit)) {
      held.admitted_.emplace(value);
      return std::string{value};
    }
    auto const mark = std::hash<std::string_view>{}(value);
    if (held.replaced_.size() < replaced_memory) {
      counted = held.replaced_.insert(mark).second;
    } else {
      counted = true;
    }
  }
  if (counted) {
    emit(metric_point{.name_       = std::string{label_overflow_metric},
                      .unit_       = "{value}",
                      .instrument_ = instrument::counter,
                      .value_      = 1.0,
                      .attributes_ = {attribute{.key_ = "metric", .value_ = std::string{metric}}},
                      .time_       = std::chrono::system_clock::now()});
  }
  return "other";
}

auto trace_id_of(std::string_view identity) -> trace_id {
  auto digits = std::string{};
  for (auto const character : identity) {
    if (character != '-') {
      digits.push_back(character);
    }
  }
  auto id = trace_id{};
  if (digits.size() == 32 && from_hex(digits, id)) {
    return id;
  }
  static_cast<void>(from_hex(crypto::sha256_hex(identity), id));
  return id;
}

auto span_id_of(std::string_view identity, std::uint64_t sequence) -> span_id {
  auto id = span_id{};
  static_cast<void>(from_hex(crypto::sha256_hex(std::format("{}\n{}", identity, sequence)), id));
  return id;
}

auto run_trace(std::string_view root_run_id, std::string_view run_id) -> log::trace_context {
  return log::trace_context{.trace_id_ = trace_id_of(root_run_id), .span_id_ = span_id_of(run_id, 0)};
}

namespace {

auto severity_of(log::level level) -> severity {
  switch (level) {
  case log::level::trace:
    return severity::trace;
  case log::level::debug:
    return severity::debug;
  case log::level::info:
    return severity::info;
  case log::level::warn:
    return severity::warn;
  case log::level::error:
    return severity::error;
  case log::level::critical:
  case log::level::off:
    return severity::critical;
  }
  return severity::critical;
}

auto attribute_of(log::field const& item) -> attribute {
  return attribute{.key_   = std::string{item.key_},
                   .value_ = std::visit(
                       [](auto const& held) -> attribute_value {
                         if constexpr (std::same_as<std::decay_t<decltype(held)>, std::string_view>) {
                           return std::string{held};
                         } else {
                           return held;
                         }
                       },
                       item.value_)};
}

} // namespace

auto to_log_record(log::record const& entry) -> log_record {
  auto item = log_record{.time_       = entry.time_,
                         .severity_   = severity_of(entry.level_),
                         .body_       = std::string{entry.message_},
                         .attributes_ = {},
                         .trace_id_   = std::nullopt,
                         .span_id_    = std::nullopt};
  item.attributes_.reserve(entry.fields_.size() + 1);
  if (!entry.component_.empty()) {
    item.attributes_.push_back(attribute{.key_ = "component", .value_ = std::string{entry.component_}});
  }
  for (auto const& field : entry.fields_) {
    // A local-only field, such as a failure's message, is for the process's own output and never leaves it.
    if (!field.local_only_) {
      item.attributes_.push_back(attribute_of(field));
    }
  }
  if (entry.trace_) {
    item.trace_id_ = entry.trace_->trace_id_;
    item.span_id_  = entry.trace_->span_id_;
  }
  return item;
}

auto log_sink(log::sink beside) -> log::sink {
  return [beside = std::move(beside)](log::record const& entry) {
    if (beside) {
      beside(entry);
    }
    if (installed()) {
      emit(to_log_record(entry));
    }
  };
}

auto settings_from(environment const& lookup, std::string_view default_service_name)
    -> std::expected<std::optional<settings>, error> {
  if (lowercase(trimmed(lookup("OTEL_SDK_DISABLED"))) == "true") {
    return std::nullopt;
  }
  auto const url = trimmed(lookup("OTEL_EXPORTER_OTLP_ENDPOINT"));
  if (url.empty()) {
    return std::nullopt;
  }
  auto const allow_remote = trimmed(lookup("CENTURION_OTLP_ALLOW_REMOTE")) == "1";
  auto       parsed       = parse_endpoint(url, allow_remote);
  if (!parsed) {
    return std::unexpected(parsed.error());
  }
  auto service = trimmed(lookup("OTEL_SERVICE_NAME"));
  if (service.empty()) {
    service = std::string{default_service_name};
  }
  return settings{.endpoint_ = std::move(*parsed), .allow_remote_ = allow_remote, .service_name_ = std::move(service)};
}

auto install_from(environment const& lookup, std::string_view default_service_name, diagnostic report, batch_options options)
    -> std::shared_ptr<pipeline> {
  if (!report) {
    report = to_stderr;
  }
  auto selected = settings_from(lookup, default_service_name);
  if (!selected) {
    report(std::format("telemetry: OTEL_EXPORTER_OTLP_ENDPOINT refused, nothing is sent: {}", selected.error().message()));
    return {};
  }
  if (!*selected) {
    return {};
  }
  auto target = make_otlp_http_json(otlp_options{.endpoint_     = (*selected)->endpoint_,
                                                 .allow_remote_ = (*selected)->allow_remote_,
                                                 .service_name_ = (*selected)->service_name_,
                                                 .resource_     = {},
                                                 .diagnostic_   = report});
  auto active = std::make_shared<pipeline>(std::move(target), options);
  install(active);
  return active;
}

auto process_environment() -> environment {
  return [](std::string_view name) -> std::optional<std::string> {
    auto const* value = std::getenv(std::string{name}.c_str());
    if (value == nullptr) {
      return std::nullopt;
    }
    return std::string{value};
  };
}

} // namespace centurion::engine::telemetry
