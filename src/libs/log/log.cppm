/// @file
/// @brief Engine logging: structured records, levels, format-string helpers, and a replaceable sink.
///
/// Replaces the earlier private logging module for the engine. A record has a level, a component, a fixed message, typed fields
/// and, when it is written inside a span, that span's trace and span ids. A `logger` names
/// the component and writes records; the format-string helpers remain for messages not yet given a component and fields. A
/// consumer installs its own sink with `set_sink` to route engine logs into its own logging; otherwise the default sink writes to
/// stderr through Quill's background thread, which starts on the first message the default sink receives.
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

/// Returns @p value as a field holds it: an unsigned value above `INT64_MAX` is clamped to it.
/// @tparam Integer The value's type.
/// @param value The value.
/// @return It as a signed 64-bit integer.
template <std::integral Integer> constexpr auto as_int64(Integer value) noexcept -> std::int64_t {
  if constexpr (std::is_unsigned_v<Integer>) {
    constexpr auto ceiling = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
    return static_cast<std::int64_t>(std::min(static_cast<std::uint64_t>(value), ceiling));
  } else {
    return static_cast<std::int64_t>(value);
  }
}

/// A field's value: a string, an integer or a boolean, never nested.
export using field_value = std::variant<std::string_view, std::int64_t, bool>;

/// One field of a record: a `snake_case` key and a value that identifies or measures, never a secret or text a user
/// wrote. Its views must outlive the call that writes the record.
///
/// A field made by `local` is for a person reading the process's own output: the stderr sink prints it, and a sink that
/// exports records elsewhere (such as the OTLP bridge) must drop it. A failure's message goes there, because it can
/// hold a path or a statement; the failure's code goes in an ordinary field.
export struct field {
  std::string_view key_;               ///< The field's name, such as `run_id`.
  field_value      value_;             ///< Its value.
  bool             local_only_{false}; ///< Whether only this process's own output may carry it.

  /// Makes a field that stays in this process's own output.
  /// @param key The name.
  /// @param value The value; viewed, not copied.
  /// @return The field.
  [[nodiscard]] static auto local(std::string_view key, std::string_view value) noexcept -> field {
    auto item        = field{key, value};
    item.local_only_ = true;
    return item;
  }

  /// Makes a string field.
  /// @param key The name.
  /// @param value The value; viewed, not copied.
  constexpr field(std::string_view key, std::string_view value) noexcept : key_{key}, value_{value} {
  }
  /// Makes a string field from a string literal or a C string.
  /// @param key The name.
  /// @param value The value; viewed, not copied.
  constexpr field(std::string_view key, char const* value) noexcept : key_{key}, value_{std::string_view{value}} {
  }
  /// Makes a string field from a string.
  /// @param key The name.
  /// @param value The value; viewed, not copied.
  field(std::string_view key, std::string const& value) noexcept : key_{key}, value_{std::string_view{value}} {
  }
  /// Makes a boolean field.
  /// @param key The name.
  /// @param value The value.
  constexpr field(std::string_view key, bool value) noexcept : key_{key}, value_{value} {
  }
  /// Makes an integer field. An unsigned value above `INT64_MAX` is clamped to it.
  /// @tparam Integer The value's type.
  /// @param key The name.
  /// @param value The value.
  template <std::integral Integer>
    requires(!std::same_as<Integer, bool> && !std::same_as<Integer, char>)
  constexpr field(std::string_view key, Integer value) noexcept : key_{key}, value_{as_int64(value)} {
  }
};

/// The span a record was written inside: its trace's 16 bytes and its own 8, as OTLP has them.
export struct trace_context {
  std::array<std::uint8_t, 16> trace_id_{}; ///< The trace.
  std::array<std::uint8_t, 8>  span_id_{};  ///< The span.

  /// Compares two contexts.
  /// @return Whether both ids are equal.
  auto operator==(trace_context const&) const -> bool = default;
};

/// One record, as a sink receives it. Its views are valid only during the call.
export struct record {
  level                                 level_;     ///< The record's severity.
  std::string_view                      message_;   ///< A fixed text naming what happened, or a formatted message.
  std::chrono::system_clock::time_point time_;      ///< When the record was written.
  std::string_view                      component_; ///< The dotted part of the program that wrote it; empty if unnamed.
  std::span<field const>                fields_;    ///< The values, in the order written.
  std::optional<trace_context>          trace_;     ///< The span it was written inside, if any.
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

/// Returns the default sink, which writes each record to stderr as `component: message key=value ...`. A sink that
/// adds a destination calls it to keep stderr.
/// @return The sink.
export [[nodiscard]] auto stderr_sink() -> sink;

/// Returns the text the stderr sink writes for @p entry after its time and level: `component: message key=value ...`.
/// A string value that is empty or holds a space, a quote, an equals sign, a backslash or a control character is
/// quoted, with quotes and backslashes escaped and control characters as `\xNN`.
/// @param entry The record.
/// @return The text.
export [[nodiscard]] auto stderr_text(record const& entry) -> std::string;

/// Returns the span the calling thread is inside, as the innermost live `scoped_trace` set it.
/// @return The context, or empty.
export [[nodiscard]] auto current_trace() noexcept -> std::optional<trace_context>;

/// Makes records written on this thread during its lifetime carry @p context, unless a record names its own. Restores
/// the previous context when destroyed. Not for code that may resume on another thread, such as a coroutine across a
/// suspension: name the context on the `logger` there.
export class scoped_trace {
  std::optional<trace_context> _previous;

public:
  /// Enters @p context on this thread.
  /// @param context The span's ids.
  explicit scoped_trace(trace_context context) noexcept;
  /// Restores the context this one replaced.
  ~scoped_trace();
  scoped_trace(scoped_trace const&)                    = delete;
  scoped_trace(scoped_trace&&)                         = delete;
  auto operator=(scoped_trace const&) -> scoped_trace& = delete;
  auto operator=(scoped_trace&&) -> scoped_trace&      = delete;
};

/// Sends an already formatted message to the sink if its level is enabled. It has no component and no fields; it
/// carries the thread's `current_trace`.
/// @param severity The message's level.
/// @param message The message.
export auto emit(level severity, std::string_view message) -> void;

/// Sends a record to the sink if its level is enabled.
/// @param severity The record's level.
/// @param component The dotted part of the program that writes it, such as `engine.workflow`.
/// @param message A fixed text naming what happened; it carries no values.
/// @param fields The values.
/// @param trace The span it is written inside; empty means the thread's `current_trace`.
export auto emit(level severity, std::string_view component, std::string_view message, std::span<field const> fields,
                 std::optional<trace_context> trace = std::nullopt) -> void;

/// Writes structured records for one component: a fixed message and typed fields per record. Cheap to copy;
/// the component's text must outlive it, as a literal does.
export class logger {
  std::string_view             _component;
  std::optional<trace_context> _trace;

public:
  /// Names the component.
  /// @param component A dotted, lower-case name, such as `engine.workflow`.
  explicit constexpr logger(std::string_view component) noexcept : _component{component} {
  }

  /// Returns the component's name.
  /// @return The name.
  [[nodiscard]] constexpr auto component() const noexcept -> std::string_view {
    return _component;
  }

  /// Returns a copy whose records carry @p context, for code that is inside a span but not on one thread.
  /// @param context The span's ids, or empty for the thread's `current_trace`.
  /// @return The copy.
  [[nodiscard]] auto in(std::optional<trace_context> context) const -> logger {
    auto copy   = *this;
    copy._trace = context;
    return copy;
  }

  /// Writes a record at @p severity.
  /// @param severity The record's level.
  /// @param message A fixed text naming what happened.
  /// @param fields The values.
  auto write(level severity, std::string_view message, std::initializer_list<field> fields = {}) const -> void {
    if (enabled(severity)) {
      emit(severity, _component, message, std::span<field const>{fields.begin(), fields.size()}, _trace);
    }
  }

  /// Writes a `trace` record.
  /// @param message A fixed text naming what happened.
  /// @param fields The values.
  auto trace(std::string_view message, std::initializer_list<field> fields = {}) const -> void {
    write(level::trace, message, fields);
  }
  /// Writes a `debug` record.
  /// @param message A fixed text naming what happened.
  /// @param fields The values.
  auto debug(std::string_view message, std::initializer_list<field> fields = {}) const -> void {
    write(level::debug, message, fields);
  }
  /// Writes an `info` record.
  /// @param message A fixed text naming what happened.
  /// @param fields The values.
  auto info(std::string_view message, std::initializer_list<field> fields = {}) const -> void {
    write(level::info, message, fields);
  }
  /// Writes a `warn` record: a failure the component recovered from or refused on purpose.
  /// @param message A fixed text naming what happened.
  /// @param fields The values.
  auto warn(std::string_view message, std::initializer_list<field> fields = {}) const -> void {
    write(level::warn, message, fields);
  }
  /// Writes an `error` record: a failure the component could not recover from in the operation at hand.
  /// @param message A fixed text naming what happened.
  /// @param fields The values.
  auto error(std::string_view message, std::initializer_list<field> fields = {}) const -> void {
    write(level::error, message, fields);
  }
  /// Writes a `critical` record: a failure after which the program stops or can no longer do its work.
  /// @param message A fixed text naming what happened.
  /// @param fields The values.
  auto critical(std::string_view message, std::initializer_list<field> fields = {}) const -> void {
    write(level::critical, message, fields);
  }
};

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
