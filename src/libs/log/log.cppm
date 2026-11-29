/// @file
/// @brief Engine logging: levels, format-string helpers, and a replaceable sink.
///
/// Replaces `etc.log` for the engine. Messages are formatted eagerly with `std::format` only when their level is
/// enabled, then handed to the sink. A consumer installs its own sink with `set_sink` to route engine logs into its
/// own logging; otherwise the default sink writes to stderr through Quill's background thread, which starts on the
/// first message the default sink receives.
export module centurion.engine.log;

import std;

namespace centurion::engine::log {

/// Message severity, lowest first.
export enum class level : std::uint8_t {
  trace,    ///< Fine-grained tracing.
  debug,    ///< Diagnostics for developers.
  info,     ///< Normal operation worth recording.
  warn,     ///< Something unexpected that the engine handled.
  error,    ///< A failure.
  critical, ///< A failure the process may not survive.
  off       ///< Disables all messages when used as the minimum level.
};

/// Returns the lowercase name of @p severity.
/// @param severity The level.
/// @return Its name, such as `"info"`.
export [[nodiscard]] auto level_name(level severity) -> std::string_view;

/// One formatted message, as a sink receives it. Valid only during the call.
export struct record {
  level                                 level_;   ///< The message's severity.
  std::string_view                      message_; ///< The formatted message.
  std::chrono::system_clock::time_point time_;    ///< When the message was emitted.
};

/// Receives every enabled message. Called on the emitting thread; it must be
/// thread-safe and must not log through this module.
export using sink = std::function<void(record const&)>;

/// Sets the minimum level that reaches the sink. The default is `info`.
/// @param minimum The lowest level emitted.
export auto set_level(level minimum) -> void;

/// Returns the minimum level that reaches the sink.
/// @return The current minimum.
export [[nodiscard]] auto minimum_level() -> level;

/// Returns whether a message of @p severity would reach the sink.
/// @param severity The level to test.
/// @return Whether it is enabled.
export [[nodiscard]] auto enabled(level severity) -> bool;

/// Replaces the sink. An empty function restores the default stderr sink.
/// @param replacement The new sink.
export auto set_sink(sink replacement) -> void;

/// Sends an already formatted message to the sink if its level is enabled.
/// @param severity The message's level.
/// @param message The message.
export auto emit(level severity, std::string_view message) -> void;

/// Formats and emits a message at @p severity.
/// @tparam Args The format arguments' types.
/// @param severity The message's level.
/// @param format The format string.
/// @param args The format arguments.
export template <typename... Args> auto write(level severity, std::format_string<Args...> format, Args&&... args) -> void {
  if (enabled(severity)) {
    emit(severity, std::format(format, std::forward<Args>(args)...));
  }
}

/// Formats and emits a `trace` message.
/// @tparam Args The format arguments' types.
/// @param format The format string.
/// @param args The format arguments.
export template <typename... Args> auto trace(std::format_string<Args...> format, Args&&... args) -> void {
  write(level::trace, format, std::forward<Args>(args)...);
}

/// Formats and emits a `debug` message.
/// @tparam Args The format arguments' types.
/// @param format The format string.
/// @param args The format arguments.
export template <typename... Args> auto debug(std::format_string<Args...> format, Args&&... args) -> void {
  write(level::debug, format, std::forward<Args>(args)...);
}

/// Formats and emits an `info` message.
/// @tparam Args The format arguments' types.
/// @param format The format string.
/// @param args The format arguments.
export template <typename... Args> auto info(std::format_string<Args...> format, Args&&... args) -> void {
  write(level::info, format, std::forward<Args>(args)...);
}

/// Formats and emits a `warn` message.
/// @tparam Args The format arguments' types.
/// @param format The format string.
/// @param args The format arguments.
export template <typename... Args> auto warn(std::format_string<Args...> format, Args&&... args) -> void {
  write(level::warn, format, std::forward<Args>(args)...);
}

/// Formats and emits an `error` message.
/// @tparam Args The format arguments' types.
/// @param format The format string.
/// @param args The format arguments.
export template <typename... Args> auto error(std::format_string<Args...> format, Args&&... args) -> void {
  write(level::error, format, std::forward<Args>(args)...);
}

/// Formats and emits a `critical` message.
/// @tparam Args The format arguments' types.
/// @param format The format string.
/// @param args The format arguments.
export template <typename... Args> auto critical(std::format_string<Args...> format, Args&&... args) -> void {
  write(level::critical, format, std::forward<Args>(args)...);
}

} // namespace centurion::engine::log
