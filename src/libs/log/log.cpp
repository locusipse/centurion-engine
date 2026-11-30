/// @file
/// @brief Implements the level filter, the replaceable sink, and the default Quill stderr sink.
module;

#include <quill/Backend.h>
#include <quill/Frontend.h>
#include <quill/LogMacros.h>
#include <quill/Logger.h>
#include <quill/sinks/ConsoleSink.h>

module centurion.engine.log;

import std;

namespace centurion::engine::log {

namespace {

std::atomic<level> minimum{level::info};

std::mutex            sink_mutex;
std::shared_ptr<sink> installed_sink; // null means the default sink

auto default_logger() -> quill::Logger* {
  static auto* const logger = [] {
    auto config = quill::ConsoleSinkConfig{};
    config.set_stream("stderr");
    auto  console = quill::Frontend::create_or_get_sink<quill::ConsoleSink>("centurion.engine.stderr", config);
    auto* result  = quill::Frontend::create_or_get_logger(
        "centurion.engine", std::move(console),
        quill::PatternFormatterOptions{"%(time) %(log_level:<8) centurion.engine: %(message)"});
    quill::Backend::start();
    return result;
  }();
  return logger;
}

auto write_default(record const& entry) -> void {
  auto* const logger = default_logger();
  switch (entry.level_) {
  case level::trace:
    QUILL_LOG_TRACE_L1(logger, "{}", entry.message_);
    break;
  case level::debug:
    QUILL_LOG_DEBUG(logger, "{}", entry.message_);
    break;
  case level::info:
    QUILL_LOG_INFO(logger, "{}", entry.message_);
    break;
  case level::warn:
    QUILL_LOG_WARNING(logger, "{}", entry.message_);
    break;
  case level::error:
    QUILL_LOG_ERROR(logger, "{}", entry.message_);
    break;
  case level::critical:
  case level::off:
    QUILL_LOG_CRITICAL(logger, "{}", entry.message_);
    break;
  }
}

} // namespace

auto level_name(level severity) -> std::string_view {
  switch (severity) {
  case level::trace:
    return "trace";
  case level::debug:
    return "debug";
  case level::info:
    return "info";
  case level::warn:
    return "warn";
  case level::error:
    return "error";
  case level::critical:
    return "critical";
  case level::off:
    return "off";
  }
  return "unknown";
}

auto set_level(level new_minimum) -> void {
  minimum.store(new_minimum, std::memory_order_relaxed);
}

auto minimum_level() -> level {
  return minimum.load(std::memory_order_relaxed);
}

auto enabled(level severity) -> bool {
  auto const floor = minimum_level();
  return severity != level::off && floor != level::off && severity >= floor;
}

auto set_sink(sink replacement) -> void {
  auto                   next = replacement ? std::make_shared<sink>(std::move(replacement)) : std::shared_ptr<sink>{};
  std::scoped_lock const lock{sink_mutex};
  installed_sink = std::move(next);
}

auto emit(level severity, std::string_view message) -> void {
  if (!enabled(severity)) {
    return;
  }
  std::shared_ptr<sink> current;
  {
    std::scoped_lock const lock{sink_mutex};
    current = installed_sink;
  }
  record const entry{.level_ = severity, .message_ = message, .time_ = std::chrono::system_clock::now()};
  if (current) {
    (*current)(entry);
  } else {
    write_default(entry);
  }
}

} // namespace centurion::engine::log
