/// @file
/// @brief Classified errors: one carrier type shared by every engine module's error codes.
export module centurion.engine.error;

import std;

namespace centurion::engine::error {

/// Satisfied by scoped enumerations usable as a module's error classification.
/// Unscoped enumerators convert implicitly to `int`; scoped ones do not.
/// @tparam Code The type to test.
export template <class Code>
concept code_type = std::is_enum_v<Code> && !std::is_convertible_v<Code, int>;

/// Carrier for one module's classified errors. Each module keeps its own
/// documented `error_code` enumeration, the stable and branchable part, and
/// aliases this template: `export using error = error::basic_error<error_code>;`.
/// Call sites construct with a code and a diagnostic, branch on `code()`, and
/// render `message()`. Replaces the earlier private error type with the same surface.
/// @tparam Code The module's error classification.
export template <code_type Code> class basic_error {
  Code                 _code;
  std::string          _message;
  std::source_location _location;

public:
  /// Constructs a classified error.
  /// @param code The stable classification.
  /// @param message A human-readable diagnostic.
  /// @param location Where the error was created; captured automatically.
  basic_error(Code code, std::string message, std::source_location location = std::source_location::current())
      : _code(code), _message(std::move(message)), _location(location) {
  }

  /// Returns the stable classification.
  /// @return The error code.
  [[nodiscard]] auto code() const noexcept -> Code {
    return _code;
  }

  /// Returns the human-readable diagnostic.
  /// @return The message, owned by this error.
  [[nodiscard]] auto message() const noexcept -> std::string_view {
    return _message;
  }

  /// Returns where the error was created.
  /// @return The captured source location.
  [[nodiscard]] auto location() const noexcept -> std::source_location const& {
    return _location;
  }
};

} // namespace centurion::engine::error
