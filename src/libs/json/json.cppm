/// @file
/// @brief Reads and writes JSON: a parsed document with typed, bounds-checked access, and a strict writer.
///
/// Replaces the earlier private JSON module with the same surface for the parts the engine uses. Parsing goes through Glaze in
/// the implementation unit; no Glaze type appears here. Integers keep their full 64-bit range, objects keep their member order,
/// and every failure is a classified `error` value, never an exception.
export module centurion.engine.json;

import std;
import centurion.engine.error;

namespace centurion::engine::json {

/// Stable classification of JSON failures.
export enum class error_code {
  parse_failed,      ///< The input is not valid JSON (or nests deeper than the limit).
  not_found,         ///< A pointer or key named no existing location.
  wrong_type,        ///< The value exists, but not as the requested type or range.
  non_finite_number, ///< A written double was NaN or infinite.
  malformed_document ///< Writer misuse: unbalanced, key-less or root-less output.
};

/// The JSON module's classified error.
export using error = centurion::engine::error::basic_error<error_code>;

/// The deepest nesting of arrays and objects a document may have (Glaze's
/// recursion limit; simdjson's was 1024, which the engine never needed).
export inline constexpr std::size_t max_depth = 256;

/// The type a parsed value holds. An integer is `signed_integer` when it fits
/// `std::int64_t` and `unsigned_integer` when it fits only `std::uint64_t`; a
/// number with a fraction or exponent is `floating`.
export enum class value_type {
  object,           ///< A JSON object.
  array,            ///< A JSON array.
  string,           ///< A JSON string.
  signed_integer,   ///< An integer that fits std::int64_t.
  unsigned_integer, ///< An integer above std::int64_t's range that fits std::uint64_t.
  floating,         ///< A number with a fraction or exponent.
  boolean,          ///< true or false.
  null              ///< null.
};

namespace detail {
struct access;
struct document_impl;
} // namespace detail

export class object;
export class array;

/// A handle to one parsed value. Trivially copyable; valid only while its
/// document lives.
export class value {
  friend struct detail::access;
  void const* _node{};

  [[nodiscard]] auto get_bool() const -> std::expected<bool, error>;
  [[nodiscard]] auto get_int64() const -> std::expected<std::int64_t, error>;
  [[nodiscard]] auto get_uint64() const -> std::expected<std::uint64_t, error>;
  [[nodiscard]] auto get_double() const -> std::expected<double, error>;
  [[nodiscard]] auto get_string_view() const -> std::expected<std::string_view, error>;

public:
  /// Constructs a handle to nothing. Only a handle obtained from a document is usable.
  value() = default;

  /// Returns the type of the value.
  /// @return The value's classification.
  [[nodiscard]] auto type() const -> value_type;

  /// Reads the value as @p Value: `bool`, `std::int64_t`, `std::uint64_t`,
  /// `double` (integers convert), `std::string_view` (borrowed from the
  /// document) or `std::string` (copied).
  /// @tparam Value The requested type.
  /// @return The value, or `wrong_type` when it is another type or out of range.
  template <typename Value> [[nodiscard]] auto get() const -> std::expected<Value, error> {
    if constexpr (std::same_as<Value, bool>) {
      return get_bool();
    } else if constexpr (std::same_as<Value, std::int64_t>) {
      return get_int64();
    } else if constexpr (std::same_as<Value, std::uint64_t>) {
      return get_uint64();
    } else if constexpr (std::same_as<Value, double>) {
      return get_double();
    } else if constexpr (std::same_as<Value, std::string_view>) {
      return get_string_view();
    } else if constexpr (std::same_as<Value, std::string>) {
      return get_string_view().transform([](std::string_view text) { return std::string{text}; });
    } else {
      static_assert(false, "json::value::get supports bool, int64, uint64, double, string_view and string");
    }
  }

  /// Reads the value as an object.
  /// @return The object, or `wrong_type`.
  [[nodiscard]] auto get_object() const -> std::expected<object, error>;

  /// Reads the value as an array.
  /// @return The array, or `wrong_type`.
  [[nodiscard]] auto get_array() const -> std::expected<array, error>;

  /// Finds a value by RFC 6901 JSON pointer, relative to this value. The empty
  /// pointer names this value; `~1` and `~0` escape `/` and `~`.
  /// @param pointer The pointer.
  /// @return The value found, or `not_found`.
  [[nodiscard]] auto at_pointer(std::string_view pointer) const -> std::expected<value, error>;

  /// Finds an object member by its literal key (no pointer escaping). An
  /// object holds each key once: when the input repeats a key, the last
  /// occurrence wins.
  /// @param key The member's key.
  /// @return The member's value, `not_found`, or `wrong_type` if this is not an object.
  [[nodiscard]] auto at_key(std::string_view key) const -> std::expected<value, error>;
};

/// One object member, as object iteration yields it.
export struct member {
  std::string_view key_;   ///< The member's key, borrowed from the document.
  json::value      value_; ///< The member's value.
};

/// An object, iterable in document order.
export class object {
  friend struct detail::access;
  void const* _node{};

public:
  /// Forward iterator over the members.
  class iterator {
    friend struct detail::access;
    void const* _node{};
    std::size_t _index{};

  public:
    /// Returns the current member.
    /// @return The member.
    [[nodiscard]] auto operator*() const -> member;
    /// Advances to the next member.
    /// @return This iterator.
    auto operator++() -> iterator&;
    /// Compares positions.
    /// @param other The other iterator.
    /// @return Whether both name the same member.
    [[nodiscard]] auto operator==(iterator const& other) const -> bool = default;
  };

  /// Returns the number of members (each key once).
  /// @return The member count.
  [[nodiscard]] auto size() const -> std::size_t;
  /// Returns an iterator at the first member.
  /// @return The begin iterator.
  [[nodiscard]] auto begin() const -> iterator;
  /// Returns the past-the-end iterator.
  /// @return The end iterator.
  [[nodiscard]] auto end() const -> iterator;
};

/// An array, iterable in order.
export class array {
  friend struct detail::access;
  void const* _node{};

public:
  /// Forward iterator over the elements.
  class iterator {
    friend struct detail::access;
    void const* _node{};
    std::size_t _index{};

  public:
    /// Returns the current element.
    /// @return The element.
    [[nodiscard]] auto operator*() const -> value;
    /// Advances to the next element.
    /// @return This iterator.
    auto operator++() -> iterator&;
    /// Compares positions.
    /// @param other The other iterator.
    /// @return Whether both name the same element.
    [[nodiscard]] auto operator==(iterator const& other) const -> bool = default;
  };

  /// Returns the number of elements.
  /// @return The element count.
  [[nodiscard]] auto size() const -> std::size_t;
  /// Returns an iterator at the first element.
  /// @return The begin iterator.
  [[nodiscard]] auto begin() const -> iterator;
  /// Returns the past-the-end iterator.
  /// @return The end iterator.
  [[nodiscard]] auto end() const -> iterator;
};

/// A parsed JSON document. Owns its values; move-only. Parsing copies the
/// input, so the caller's text may go away.
export class document {
  std::unique_ptr<detail::document_impl> _impl;

  explicit document(std::unique_ptr<detail::document_impl> impl);

public:
  /// Parses @p text as one JSON value (RFC 8259): UTF-8, no comments, nothing
  /// but whitespace after the value, at most `max_depth` levels of nesting,
  /// and integers within 64 bits. A number with a fraction or an exponent is
  /// floating, even when its value is integral (`1e2`).
  /// @param text The JSON text.
  /// @return The document, or `parse_failed` with the parser's diagnostic.
  [[nodiscard]] static auto parse(std::string_view text) -> std::expected<document, error>;

  /// Releases the document and every value borrowed from it.
  ~document();
  /// Moves a document; values borrowed from it stay valid.
  /// @param other The document to move from.
  document(document&& other) noexcept;
  /// Moves a document; values borrowed from it stay valid.
  /// @param other The document to move from.
  /// @return This document.
  auto operator=(document&& other) noexcept -> document&;
  document(document const&)                    = delete;
  auto operator=(document const&) -> document& = delete;

  /// Returns the root value.
  /// @return The root.
  [[nodiscard]] auto root() const -> value;

  /// Finds a value by RFC 6901 pointer from the root.
  /// @param pointer The pointer.
  /// @return The value found, or `not_found`.
  [[nodiscard]] auto at_pointer(std::string_view pointer) const -> std::expected<value, error>;

  /// Finds a member of the root object by literal key.
  /// @param key The member's key.
  /// @return The member's value, `not_found`, or `wrong_type`.
  [[nodiscard]] auto at_key(std::string_view key) const -> std::expected<value, error>;
};

/// An append-only JSON text builder. Commas and colons are automatic, strings
/// are escaped per RFC 8259 (UTF-8 passes through), and doubles are written in
/// their shortest round-trip form. Misuse is sticky: the first error is kept
/// and returned by `finish()`, so a build chain needs one check.
export class writer {
  enum class frame_kind : std::uint8_t { object, array };
  struct frame {
    frame_kind kind_;
    bool       has_entries_;
    bool       has_key_;
  };

  std::string          _out;
  std::vector<frame>   _stack;
  bool                 _root_written{};
  bool                 _finished{};
  std::optional<error> _error;

  auto               fail(error_code code, std::string message) -> void;
  [[nodiscard]] auto before_value() -> bool;
  auto               after_value() -> void;
  auto               write_string(std::string_view text) -> void;
  auto               write_double(double number) -> void;
  auto               write_node(void const* node, std::size_t depth) -> void;

public:
  /// Opens an object.
  /// @return This writer.
  auto begin_object() -> writer&;
  /// Closes the innermost object.
  /// @return This writer.
  auto end_object() -> writer&;
  /// Opens an array.
  /// @return This writer.
  auto begin_array() -> writer&;
  /// Closes the innermost array.
  /// @return This writer.
  auto end_array() -> writer&;
  /// Writes an object member's key; the next value is its value.
  /// @param name The key.
  /// @return This writer.
  auto key(std::string_view name) -> writer&;
  /// Writes a string.
  /// @param text The string.
  /// @return This writer.
  auto value(std::string_view text) -> writer&;
  /// Writes a string; a null pointer is a `malformed_document` error.
  /// @param text The null-terminated string.
  /// @return This writer.
  auto value(char const* text) -> writer&;
  /// Writes `true` or `false`.
  /// @param flag The boolean.
  /// @return This writer.
  auto value(bool flag) -> writer&;
  /// Writes a signed integer.
  /// @param number The integer.
  /// @return This writer.
  auto value(std::int64_t number) -> writer&;
  /// Writes an unsigned integer.
  /// @param number The integer.
  /// @return This writer.
  auto value(std::uint64_t number) -> writer&;
  /// Writes an integer of any other width, by its signedness.
  /// @tparam Integer The integer type.
  /// @param number The integer.
  /// @return This writer.
  template <std::integral Integer>
    requires(!std::same_as<Integer, bool> && !std::same_as<Integer, std::int64_t> && !std::same_as<Integer, std::uint64_t>)
  auto value(Integer number) -> writer& {
    if constexpr (std::is_signed_v<Integer>) {
      return value(static_cast<std::int64_t>(number));
    } else {
      return value(static_cast<std::uint64_t>(number));
    }
  }
  /// Writes a double; NaN and infinity are a `non_finite_number` error.
  /// @param number The double.
  /// @return This writer.
  auto value(double number) -> writer&;
  /// Writes a parsed value, containers recursively, members in order.
  /// @param element The value.
  /// @return This writer.
  auto value(json::value const& element) -> writer&;
  /// Writes `null`.
  /// @return This writer.
  auto null() -> writer&;
  /// Ends the document. Call once.
  /// @return The JSON text, or the first error recorded.
  [[nodiscard]] auto finish() -> std::expected<std::string, error>;
};

/// Renders a parsed value as compact JSON: members in document order, no
/// insignificant whitespace, doubles in shortest round-trip form.
/// @param element The value (a root or any subtree).
/// @return The JSON text, or the writer's error.
export [[nodiscard]] auto minify(json::value const& element) -> std::expected<std::string, error>;

} // namespace centurion::engine::json
