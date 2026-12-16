/// @file
/// @brief Implements JSON parsing over Glaze's generic DOM, and the strict writer.
///
/// Values are Glaze `generic_u64` nodes (unsigned, then signed, then double; insertion-ordered objects) owned by
/// the document. Handles are pointers into that tree, which is never modified after parsing.
module;

#include <glaze/json.hpp>

module centurion.engine.json;

import std;

namespace centurion::engine::json {

namespace {

using node = glz::generic_u64;

// Strict reading: reject anything after the value, and validate skipped content.
struct strict_options : glz::opts {
  bool validate_trailing_whitespace = true;
  bool validate_skipped             = true;
};

auto as_node(void const* handle) -> node const& {
  return *static_cast<node const*>(handle);
}

auto describe(value_type type) -> std::string_view {
  switch (type) {
  case value_type::object:
    return "an object";
  case value_type::array:
    return "an array";
  case value_type::string:
    return "a string";
  case value_type::signed_integer:
    return "a signed integer";
  case value_type::unsigned_integer:
    return "an unsigned integer";
  case value_type::floating:
    return "a floating-point number";
  case value_type::boolean:
    return "a boolean";
  case value_type::null:
    return "null";
  }
  return "an unknown value";
}

auto classify(node const& element) -> value_type {
  if (element.holds<node::object_t>()) {
    return value_type::object;
  }
  if (element.holds<node::array_t>()) {
    return value_type::array;
  }
  if (element.holds<std::string>()) {
    return value_type::string;
  }
  if (element.holds<std::int64_t>()) {
    return value_type::signed_integer;
  }
  if (auto const* number = element.get_if<std::uint64_t>()) {
    return *number <= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) ? value_type::signed_integer
                                                                                           : value_type::unsigned_integer;
  }
  if (element.holds<double>()) {
    return value_type::floating;
  }
  if (element.holds<bool>()) {
    return value_type::boolean;
  }
  return value_type::null;
}

auto wrong_type(std::string_view wanted, node const& element) -> error {
  return error{error_code::wrong_type, std::format("expected {}, found {}", wanted, describe(classify(element)))};
}

// Whether an integer token (optional '-', then digits) fits std::int64_t, or std::uint64_t when non-negative.
auto fits_64_bits(std::string_view token) -> bool {
  auto const parses = [token](auto number) {
    auto const [end, status] = std::from_chars(token.data(), token.data() + token.size(), number);
    return status == std::errc{} && end == token.data() + token.size();
  };
  return token.front() == '-' ? parses(std::int64_t{}) : parses(std::uint64_t{});
}

// One lexical pass over the text, outside string literals, before Glaze reads it:
//
// - nesting deeper than max_depth is refused before Glaze recurses into it;
// - an integer outside the 64-bit range is refused, as the earlier private JSON module's strict default did, instead of silently
// becoming a
//   double;
// - a number written with an exponent but no fraction (`1e2`) gets `.0` before its exponent, so it reads as
//   floating, as every number with a fraction or exponent does. Glaze would otherwise read an integral value as an
//   integer, and a double written as `1e+16` would not come back as a double.
//
// Malformed tokens are copied unchanged for Glaze to reject with its own diagnostic.
auto prepare(std::string_view text) -> std::expected<std::string, error> {
  std::string prepared;
  prepared.reserve(text.size() + 8);
  std::size_t depth     = 0;
  bool        in_string = false;
  bool        escaped   = false;
  std::size_t index     = 0;
  while (index < text.size()) {
    char const character = text[index];
    if (in_string) {
      prepared.push_back(character);
      ++index;
      if (escaped) {
        escaped = false;
      } else if (character == '\\') {
        escaped = true;
      } else if (character == '"') {
        in_string = false;
      }
      continue;
    }
    if (character == '"') {
      in_string = true;
    } else if (character == '[' || character == '{') {
      if (++depth > max_depth) {
        return std::unexpected(error{error_code::parse_failed, std::format("the input nests deeper than {} levels", max_depth)});
      }
    } else if ((character == ']' || character == '}') && depth > 0) {
      --depth;
    } else if (character == '-' || (character >= '0' && character <= '9')) {
      std::size_t end = index;
      while (end < text.size() && (std::isdigit(static_cast<unsigned char>(text[end])) != 0 || text[end] == '-' ||
                                   text[end] == '+' || text[end] == '.' || text[end] == 'e' || text[end] == 'E')) {
        ++end;
      }
      std::string_view const token    = text.substr(index, end - index);
      auto const             exponent = token.find_first_of("eE");
      bool const             fraction = token.find('.') != std::string_view::npos;
      bool const             negative = token.front() == '-';
      std::string_view const digits   = token.substr(negative ? 1 : 0);
      bool const             well_formed_integer =
          !digits.empty() && std::ranges::all_of(digits, [](char digit) { return digit >= '0' && digit <= '9'; });
      if (exponent == std::string_view::npos && !fraction && well_formed_integer && !fits_64_bits(token)) {
        return std::unexpected(error{error_code::parse_failed, std::format("the integer {} is outside the 64-bit range", token)});
      }
      if (exponent != std::string_view::npos && !fraction && exponent > 0) {
        prepared.append(token.substr(0, exponent));
        prepared.append(".0");
        prepared.append(token.substr(exponent));
      } else {
        prepared.append(token);
      }
      index = end;
      continue;
    }
    prepared.push_back(character);
    ++index;
  }
  return prepared;
}

// RFC 6901 reference token: decode ~1 and ~0; any other ~ escape is invalid.
auto decode_token(std::string_view token) -> std::optional<std::string> {
  std::string decoded;
  decoded.reserve(token.size());
  for (std::size_t index = 0; index < token.size(); ++index) {
    if (token[index] != '~') {
      decoded.push_back(token[index]);
      continue;
    }
    if (index + 1 == token.size()) {
      return std::nullopt;
    }
    char const next = token[++index];
    if (next == '0') {
      decoded.push_back('~');
    } else if (next == '1') {
      decoded.push_back('/');
    } else {
      return std::nullopt;
    }
  }
  return decoded;
}

// RFC 6901 array index: "0" or a digit string without a leading zero.
auto parse_index(std::string_view token) -> std::optional<std::size_t> {
  if (token.empty() || (token.size() > 1 && token.front() == '0')) {
    return std::nullopt;
  }
  std::size_t index        = 0;
  auto const [end, status] = std::from_chars(token.data(), token.data() + token.size(), index);
  if (status != std::errc{} || end != token.data() + token.size()) {
    return std::nullopt;
  }
  return index;
}

auto find_member(node::object_t const& members, std::string_view key) -> node const* {
  for (auto const& [name, element] : members) {
    if (name == key) {
      return &element;
    }
  }
  return nullptr;
}

auto navigate(node const& start, std::string_view pointer) -> std::expected<node const*, error> {
  if (pointer.empty()) {
    return &start;
  }
  if (pointer.front() != '/') {
    return std::unexpected(error{error_code::not_found, std::format("'{}' is not a JSON pointer", pointer)});
  }
  node const*      current = &start;
  std::string_view rest    = pointer.substr(1);
  for (bool more = true; more;) {
    auto const             slash = rest.find('/');
    std::string_view const token = rest.substr(0, slash);
    more                         = slash != std::string_view::npos;
    rest                         = more ? rest.substr(slash + 1) : std::string_view{};
    if (auto const* members = current->get_if<node::object_t>()) {
      auto const  key   = decode_token(token);
      node const* found = key ? find_member(*members, *key) : nullptr;
      if (found == nullptr) {
        return std::unexpected(error{error_code::not_found, std::format("no member at '{}'", pointer)});
      }
      current = found;
    } else if (auto const* elements = current->get_if<node::array_t>()) {
      auto const index = parse_index(token);
      if (!index || *index >= elements->size()) {
        return std::unexpected(error{error_code::not_found, std::format("no element at '{}'", pointer)});
      }
      current = &(*elements)[*index];
    } else {
      return std::unexpected(error{error_code::not_found, std::format("'{}' goes through a scalar", pointer)});
    }
  }
  return current;
}

} // namespace

/// @cond internal
namespace detail {

struct document_impl {
  node root_;
};

struct access {
  static auto make_value(node const& element) -> value {
    value result;
    result._node = &element;
    return result;
  }
  static auto make_object(node const& element) -> object {
    object result;
    result._node = &element;
    return result;
  }
  static auto make_array(node const& element) -> array {
    array result;
    result._node = &element;
    return result;
  }
  static auto object_iterator(void const* handle, std::size_t index) -> object::iterator {
    object::iterator result;
    result._node  = handle;
    result._index = index;
    return result;
  }
  static auto array_iterator(void const* handle, std::size_t index) -> array::iterator {
    array::iterator result;
    result._node  = handle;
    result._index = index;
    return result;
  }
  static auto node_of(value const& element) -> void const* {
    return element._node;
  }
  static auto members(object::iterator const& position) -> node::object_t const& {
    return as_node(position._node).get<node::object_t>();
  }
  static auto index(object::iterator const& position) -> std::size_t {
    return position._index;
  }
  static auto elements(array::iterator const& position) -> node::array_t const& {
    return as_node(position._node).get<node::array_t>();
  }
  static auto index(array::iterator const& position) -> std::size_t {
    return position._index;
  }
  static auto advance(object::iterator& position) -> void {
    ++position._index;
  }
  static auto advance(array::iterator& position) -> void {
    ++position._index;
  }
};

} // namespace detail
/// @endcond

// ---------------------------------------------------------------------------
// value

auto value::type() const -> value_type {
  return classify(as_node(_node));
}

auto value::get_bool() const -> std::expected<bool, error> {
  auto const& element = as_node(_node);
  if (auto const* flag = element.get_if<bool>()) {
    return *flag;
  }
  return std::unexpected(wrong_type("a boolean", element));
}

auto value::get_int64() const -> std::expected<std::int64_t, error> {
  auto const& element = as_node(_node);
  if (auto const* number = element.get_if<std::int64_t>()) {
    return *number;
  }
  if (auto const* number = element.get_if<std::uint64_t>()) {
    if (*number <= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
      return static_cast<std::int64_t>(*number);
    }
    return std::unexpected(error{error_code::wrong_type, std::format("{} is out of std::int64_t range", *number)});
  }
  return std::unexpected(wrong_type("a signed integer", element));
}

auto value::get_uint64() const -> std::expected<std::uint64_t, error> {
  auto const& element = as_node(_node);
  if (auto const* number = element.get_if<std::uint64_t>()) {
    return *number;
  }
  if (auto const* number = element.get_if<std::int64_t>()) {
    if (*number >= 0) {
      return static_cast<std::uint64_t>(*number);
    }
    return std::unexpected(error{error_code::wrong_type, std::format("{} is negative", *number)});
  }
  return std::unexpected(wrong_type("an unsigned integer", element));
}

auto value::get_double() const -> std::expected<double, error> {
  auto const& element = as_node(_node);
  if (auto const* number = element.get_if<double>()) {
    return *number;
  }
  if (auto const* number = element.get_if<std::int64_t>()) {
    return static_cast<double>(*number);
  }
  if (auto const* number = element.get_if<std::uint64_t>()) {
    return static_cast<double>(*number);
  }
  return std::unexpected(wrong_type("a number", element));
}

auto value::get_string_view() const -> std::expected<std::string_view, error> {
  auto const& element = as_node(_node);
  if (auto const* text = element.get_if<std::string>()) {
    return std::string_view{*text};
  }
  return std::unexpected(wrong_type("a string", element));
}

auto value::get_object() const -> std::expected<object, error> {
  auto const& element = as_node(_node);
  if (element.holds<node::object_t>()) {
    return detail::access::make_object(element);
  }
  return std::unexpected(wrong_type("an object", element));
}

auto value::get_array() const -> std::expected<array, error> {
  auto const& element = as_node(_node);
  if (element.holds<node::array_t>()) {
    return detail::access::make_array(element);
  }
  return std::unexpected(wrong_type("an array", element));
}

auto value::at_pointer(std::string_view pointer) const -> std::expected<value, error> {
  return navigate(as_node(_node), pointer).transform([](node const* found) { return detail::access::make_value(*found); });
}

auto value::at_key(std::string_view key) const -> std::expected<value, error> {
  auto const& element = as_node(_node);
  auto const* members = element.get_if<node::object_t>();
  if (members == nullptr) {
    return std::unexpected(wrong_type("an object", element));
  }
  if (auto const* found = find_member(*members, key)) {
    return detail::access::make_value(*found);
  }
  return std::unexpected(error{error_code::not_found, std::format("no member '{}'", key)});
}

// ---------------------------------------------------------------------------
// object and array

auto object::iterator::operator*() const -> member {
  auto const& entry = detail::access::members(*this).begin()[detail::access::index(*this)];
  return member{.key_ = entry.first, .value_ = detail::access::make_value(entry.second)};
}

auto object::iterator::operator++() -> iterator& {
  detail::access::advance(*this);
  return *this;
}

auto object::size() const -> std::size_t {
  return as_node(_node).get<node::object_t>().size();
}

auto object::begin() const -> iterator {
  return detail::access::object_iterator(_node, 0);
}

auto object::end() const -> iterator {
  return detail::access::object_iterator(_node, size());
}

auto array::iterator::operator*() const -> value {
  return detail::access::make_value(detail::access::elements(*this)[detail::access::index(*this)]);
}

auto array::iterator::operator++() -> iterator& {
  detail::access::advance(*this);
  return *this;
}

auto array::size() const -> std::size_t {
  return as_node(_node).get<node::array_t>().size();
}

auto array::begin() const -> iterator {
  return detail::access::array_iterator(_node, 0);
}

auto array::end() const -> iterator {
  return detail::access::array_iterator(_node, size());
}

// ---------------------------------------------------------------------------
// document

document::document(std::unique_ptr<detail::document_impl> impl) : _impl(std::move(impl)) {
}

document::~document()                                            = default;
document::document(document&& other) noexcept                    = default;
auto document::operator=(document&& other) noexcept -> document& = default;

auto document::parse(std::string_view text) -> std::expected<document, error> {
  // Glaze reads from a null-terminated buffer; the copy also frees the caller's text.
  auto prepared = prepare(text);
  if (!prepared) {
    return std::unexpected(prepared.error());
  }
  std::string const buffer = std::move(*prepared);
  auto              impl   = std::make_unique<detail::document_impl>();
  if (auto const failure = glz::read<strict_options{}>(impl->root_, buffer)) {
    return std::unexpected(error{error_code::parse_failed, glz::format_error(failure, buffer)});
  }
  return document{std::move(impl)};
}

auto document::root() const -> value {
  return detail::access::make_value(_impl->root_);
}

auto document::at_pointer(std::string_view pointer) const -> std::expected<value, error> {
  return root().at_pointer(pointer);
}

auto document::at_key(std::string_view key) const -> std::expected<value, error> {
  return root().at_key(key);
}

// ---------------------------------------------------------------------------
// writer

auto writer::fail(error_code code, std::string message) -> void {
  if (!_error) {
    _error = error{code, std::move(message)};
  }
}

// Places a separator before a value and checks that a value may go here.
auto writer::before_value() -> bool {
  if (_error) {
    return false;
  }
  if (_finished) {
    fail(error_code::malformed_document, "the writer already finished its document");
    return false;
  }
  if (_stack.empty()) {
    if (_root_written) {
      fail(error_code::malformed_document, "a document holds exactly one root value");
      return false;
    }
    return true;
  }
  auto& top = _stack.back();
  if (top.kind_ == frame_kind::object) {
    if (!top.has_key_) {
      fail(error_code::malformed_document, "an object member value requires a key first");
      return false;
    }
    return true;
  }
  if (top.has_entries_) {
    _out.push_back(',');
  }
  return true;
}

auto writer::after_value() -> void {
  if (_stack.empty()) {
    _root_written = true;
    return;
  }
  auto& top        = _stack.back();
  top.has_entries_ = true;
  top.has_key_     = false;
}

auto writer::write_string(std::string_view text) -> void {
  _out.push_back('"');
  for (char const character : text) {
    switch (character) {
    case '"':
      _out.append("\\\"");
      break;
    case '\\':
      _out.append("\\\\");
      break;
    case '\b':
      _out.append("\\b");
      break;
    case '\f':
      _out.append("\\f");
      break;
    case '\n':
      _out.append("\\n");
      break;
    case '\r':
      _out.append("\\r");
      break;
    case '\t':
      _out.append("\\t");
      break;
    default:
      if (static_cast<unsigned char>(character) < 0x20U) {
        _out.append(std::format("\\u{:04x}", static_cast<unsigned>(static_cast<unsigned char>(character))));
      } else {
        _out.push_back(character);
      }
    }
  }
  _out.push_back('"');
}

auto writer::write_double(double number) -> void {
  std::array<char, 32> digits{};
  auto const [end, status] = std::to_chars(digits.data(), digits.data() + digits.size(), number);
  if (status != std::errc{}) {
    fail(error_code::non_finite_number, "the double could not be formatted");
    return;
  }
  _out.append(digits.data(), end);
}

auto writer::write_node(void const* handle, std::size_t depth) -> void {
  auto const& element = as_node(handle);
  if (depth > max_depth) {
    fail(error_code::malformed_document, std::format("the value nests deeper than {} levels", max_depth));
    return;
  }
  if (auto const* members = element.get_if<node::object_t>()) {
    begin_object();
    for (auto const& [name, child] : *members) {
      key(name);
      write_node(&child, depth + 1);
    }
    end_object();
  } else if (auto const* elements = element.get_if<node::array_t>()) {
    begin_array();
    for (auto const& child : *elements) {
      write_node(&child, depth + 1);
    }
    end_array();
  } else if (auto const* text = element.get_if<std::string>()) {
    value(std::string_view{*text});
  } else if (auto const* signed_number = element.get_if<std::int64_t>()) {
    value(*signed_number);
  } else if (auto const* unsigned_number = element.get_if<std::uint64_t>()) {
    value(*unsigned_number);
  } else if (auto const* floating = element.get_if<double>()) {
    value(*floating);
  } else if (auto const* flag = element.get_if<bool>()) {
    value(*flag);
  } else {
    null();
  }
}

auto writer::begin_object() -> writer& {
  if (before_value()) {
    _out.push_back('{');
    _stack.push_back(frame{.kind_ = frame_kind::object, .has_entries_ = false, .has_key_ = false});
  }
  return *this;
}

auto writer::end_object() -> writer& {
  if (_error) {
    return *this;
  }
  if (_stack.empty() || _stack.back().kind_ != frame_kind::object || _stack.back().has_key_) {
    fail(error_code::malformed_document, "end_object without a matching open object");
    return *this;
  }
  _stack.pop_back();
  _out.push_back('}');
  after_value();
  return *this;
}

auto writer::begin_array() -> writer& {
  if (before_value()) {
    _out.push_back('[');
    _stack.push_back(frame{.kind_ = frame_kind::array, .has_entries_ = false, .has_key_ = false});
  }
  return *this;
}

auto writer::end_array() -> writer& {
  if (_error) {
    return *this;
  }
  if (_stack.empty() || _stack.back().kind_ != frame_kind::array) {
    fail(error_code::malformed_document, "end_array without a matching open array");
    return *this;
  }
  _stack.pop_back();
  _out.push_back(']');
  after_value();
  return *this;
}

auto writer::key(std::string_view name) -> writer& {
  if (_error) {
    return *this;
  }
  if (_stack.empty() || _stack.back().kind_ != frame_kind::object || _stack.back().has_key_) {
    fail(error_code::malformed_document, "a key belongs inside an object, before its value");
    return *this;
  }
  auto& top = _stack.back();
  if (top.has_entries_) {
    _out.push_back(',');
  }
  write_string(name);
  _out.push_back(':');
  top.has_key_ = true;
  return *this;
}

auto writer::value(std::string_view text) -> writer& {
  if (before_value()) {
    write_string(text);
    after_value();
  }
  return *this;
}

auto writer::value(char const* text) -> writer& {
  if (text == nullptr) {
    fail(error_code::malformed_document, "a null string pointer is not a value");
    return *this;
  }
  return value(std::string_view{text});
}

auto writer::value(bool flag) -> writer& {
  if (before_value()) {
    _out.append(flag ? "true" : "false");
    after_value();
  }
  return *this;
}

auto writer::value(std::int64_t number) -> writer& {
  if (before_value()) {
    _out.append(std::to_string(number));
    after_value();
  }
  return *this;
}

auto writer::value(std::uint64_t number) -> writer& {
  if (before_value()) {
    _out.append(std::to_string(number));
    after_value();
  }
  return *this;
}

auto writer::value(double number) -> writer& {
  if (!std::isfinite(number)) {
    fail(error_code::non_finite_number, "JSON cannot represent NaN or infinity");
    return *this;
  }
  if (before_value()) {
    write_double(number);
    after_value();
  }
  return *this;
}

auto writer::value(json::value const& element) -> writer& {
  if (!_error) {
    write_node(detail::access::node_of(element), 0);
  }
  return *this;
}

auto writer::null() -> writer& {
  if (before_value()) {
    _out.append("null");
    after_value();
  }
  return *this;
}

auto writer::finish() -> std::expected<std::string, error> {
  if (!_error && !_finished) {
    if (!_stack.empty()) {
      fail(error_code::malformed_document, "the document has unclosed objects or arrays");
    } else if (!_root_written) {
      fail(error_code::malformed_document, "the document has no root value");
    }
  }
  if (_error) {
    return std::unexpected(*_error);
  }
  if (_finished) {
    return std::unexpected(error{error_code::malformed_document, "finish was already called"});
  }
  _finished = true;
  return std::move(_out);
}

auto minify(json::value const& element) -> std::expected<std::string, error> {
  writer compact;
  compact.value(element);
  return compact.finish();
}

} // namespace centurion::engine::json
