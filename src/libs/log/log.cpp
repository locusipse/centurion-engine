/// @file
/// @brief Implements the level filter, the replaceable sink, the thread's trace context, and the default Quill stderr
/// sink.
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

thread_local std::optional<trace_context> thread_trace;

// Whether a string value must be quoted to read back as one value: it is empty, or holds a space, a quote, an equals
// sign or a control character.
auto needs_quotes(std::string_view text) -> bool {
  return text.empty() || std::ranges::any_of(text, [](char character) {
           return character == ' ' || character == '"' || character == '=' || character == '\\' ||
                  static_cast<unsigned char>(character) < 0x20;
         });
}

auto append_value(std::string& line, field_value const& value) -> void {
  if (auto const* text = std::get_if<std::string_view>(&value)) {
    if (!needs_quotes(*text)) {
      line.append(*text);
      return;
    }
    line.push_back('"');
    for (auto const character : *text) {
      if (character == '"' || character == '\\') {
        line.push_back('\\');
        line.push_back(character);
      } else if (static_cast<unsigned char>(character) < 0x20) {
        line.append(std::format("\\x{:02x}", static_cast<unsigned char>(character)));
      } else {
        line.push_back(character);
      }
    }
    line.push_back('"');
  } else if (auto const* number = std::get_if<std::int64_t>(&value)) {
    line.append(std::to_string(*number));
  } else {
    line.append(std::get<bool>(value) ? "true" : "false");
  }
}

} // namespace

auto stderr_text(record const& entry) -> std::string {
  auto line = std::string{};
  if (!entry.component_.empty()) {
    line.append(entry.component_).append(": ");
  }
  line.append(entry.message_);
  for (auto const& item : entry.fields_) {
    line.push_back(' ');
    line.append(item.key_).push_back('=');
    append_value(line, item.value_);
  }
  return line;
}

namespace {

auto write_default(record const& entry) -> void {
  auto* const logger = default_logger();
  auto const  line   = stderr_text(entry);
  switch (entry.level_) {
  case level::trace:
    QUILL_LOG_TRACE_L1(logger, "{}", line);
    break;
  case level::debug:
    QUILL_LOG_DEBUG(logger, "{}", line);
    break;
  case level::info:
    QUILL_LOG_INFO(logger, "{}", line);
    break;
  case level::warn:
    QUILL_LOG_WARNING(logger, "{}", line);
    break;
  case level::error:
    QUILL_LOG_ERROR(logger, "{}", line);
    break;
  case level::critical:
  case level::off:
    QUILL_LOG_CRITICAL(logger, "{}", line);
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

auto stderr_sink() -> sink {
  return write_default;
}

auto current_trace() noexcept -> std::optional<trace_context> {
  return thread_trace;
}

scoped_trace::scoped_trace(trace_context context) noexcept : _previous{std::exchange(thread_trace, context)} {
}

scoped_trace::~scoped_trace() {
  thread_trace = _previous;
}

auto emit(level severity, std::string_view message) -> void {
  emit(severity, {}, message, {}, std::nullopt);
}

auto emit(level severity, std::string_view component, std::string_view message, std::span<field const> fields,
          std::optional<trace_context> trace) -> void {
  if (!enabled(severity)) {
    return;
  }
  std::shared_ptr<sink> current;
  {
    std::scoped_lock const lock{sink_mutex};
    current = installed_sink;
  }
  record const entry{.level_     = severity,
                     .message_   = message,
                     .time_      = std::chrono::system_clock::now(),
                     .component_ = component,
                     .fields_    = fields,
                     .trace_     = trace ? trace : thread_trace};
  if (current) {
    (*current)(entry);
  } else {
    write_default(entry);
  }
}

} // namespace centurion::engine::log
