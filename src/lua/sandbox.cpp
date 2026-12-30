/**
 * @file
 * @brief Implements the sandbox controls and the `lua-5.5-v5` standard-library subset and `json` table.
 *
 * Every v5 library function is reached through `metered`, which charges the instruction budget for the string
 * bytes the function reads and writes. `pairs` and `next` visit keys in a sorted order, because Lua's own
 * order depends on addresses for reference keys. The replacements for `pcall`, `xpcall`, `tostring`, `string.format` and
 * `setmetatable` close the ways the stock functions would let a script catch the engine's own unwinds, see an
 * address, or depend on when the collector runs.
 * @see centurion.engine.lua
 */
module;

// Lua is compiled as C++ (see cmake/dependencies.cmake), so lua_error unwinds with an exception and the
// destructors of the C++ objects below run when an error leaves a library function.
#include <lauxlib.h>
#include <lua.h>
#include <lualib.h>

module centurion.engine.lua;

import :sandbox;
import centurion.engine.crypto;
import centurion.engine.json;
import std;

/// @cond internal
namespace centurion::engine::lua::sandbox {
namespace {

// `json.null`: a light userdata naming this object, so it is the same value everywhere in an evaluation.
int json_null_sentinel;

// Registry keys. Scripts can't reach the registry: v5 opens no `debug` library.
constexpr auto json_marks_key    = "centurion.engine.lua.json_marks";
constexpr auto string_format_key = "centurion.engine.lua.string_format";
constexpr auto json_max_depth    = std::size_t{256};
constexpr auto json_array_mark   = lua_Integer{1};
constexpr auto json_object_mark  = lua_Integer{2};

constexpr auto base_functions = std::to_array<char const*>(
    {"assert", "error", "getmetatable", "ipairs", "rawequal", "rawget", "rawlen", "rawset", "select", "tonumber", "type"});
constexpr auto string_functions =
    std::to_array<char const*>({"byte", "char", "len", "lower", "upper", "rep", "reverse", "sub", "pack", "packsize", "unpack"});
constexpr auto table_functions = std::to_array<char const*>({"concat", "insert", "move", "pack", "remove", "sort", "unpack"});
constexpr auto utf8_functions  = std::to_array<char const*>({"char", "codes", "codepoint", "len", "offset"});
constexpr auto math_functions =
    std::to_array<char const*>({"abs", "ceil", "floor", "fmod", "max", "min", "modf", "sqrt", "tointeger", "type", "ult"});
constexpr auto math_constants = std::to_array<char const*>({"huge", "pi", "maxinteger", "mininteger"});

auto string_bytes(lua_State* state, int first, int last) noexcept -> std::size_t {
  auto bytes = std::size_t{};
  for (auto index = first; index <= last; ++index) {
    if (lua_type(state, index) == LUA_TSTRING) {
      bytes += lua_rawlen(state, index);
    }
  }
  return bytes;
}

// Every v5 library function is this closure over the function it meters. It calls the function directly, in its
// own frame, so argument errors still name the function as the script called it.
auto metered(lua_State* state) -> int {
  auto const original = lua_tocfunction(state, lua_upvalueindex(1));
  auto const read     = string_bytes(state, 1, lua_gettop(state));
  auto const results  = original(state);
  auto const top      = lua_gettop(state);
  auto const written  = string_bytes(state, top - results + 1, top);
  charge(state, std::max<std::uint64_t>(1U, (read + written + bytes_per_instruction - 1U) / bytes_per_instruction));
  return results;
}

auto push_metered(lua_State* state, lua_CFunction function) -> void {
  lua_pushcfunction(state, function);
  lua_pushcclosure(state, metered, 1);
}

// Copies the named functions of the table at @p source into the table on top of the stack, metered.
auto copy_metered(lua_State* state, int source, std::span<char const* const> names) -> void {
  for (auto const* name : names) {
    lua_getfield(state, source, name);
    auto const function = lua_tocfunction(state, -1);
    lua_pop(state, 1);
    if (function == nullptr) {
      luaL_error(state, "the Lua library has no function %s", name);
    }
    push_metered(state, function);
    lua_setfield(state, -2, name);
  }
}

// ---- Changed base functions ------------------------------------------------------------------------------------

// The engine's own unwinds pass through a protected call unchanged. A memory error is recognised by its status,
// since the allocator can't mark it; everything else was marked before it was raised.
auto protected_call_failed(lua_State* state, int status) -> int {
  auto& evaluation = control_of(state);
  if (status == LUA_ERRMEM && evaluation.unwinding_ == unwind::none) {
    evaluation.unwinding_ = unwind::memory;
  }
  if (evaluation.unwinding_ != unwind::none) {
    return lua_error(state);
  }
  lua_pushboolean(state, 0);
  lua_pushvalue(state, -2);
  return 2;
}

auto safe_pcall(lua_State* state) -> int {
  luaL_checkany(state, 1);
  lua_pushboolean(state, 1);
  lua_insert(state, 1);
  auto const status = lua_pcall(state, lua_gettop(state) - 2, LUA_MULTRET, 0);
  if (status != LUA_OK) {
    return protected_call_failed(state, status);
  }
  return lua_gettop(state);
}

// xpcall's message handler, wrapped: during one of the engine's unwinds the script's handler doesn't run, so it
// can't act on a boundary it was never meant to see.
auto guarded_handler(lua_State* state) -> int {
  if (control_of(state).unwinding_ != unwind::none) {
    return 1;
  }
  lua_pushvalue(state, lua_upvalueindex(1));
  lua_insert(state, 1);
  lua_call(state, lua_gettop(state) - 1, 1);
  return 1;
}

auto safe_xpcall(lua_State* state) -> int {
  auto const arguments = lua_gettop(state);
  luaL_checktype(state, 2, LUA_TFUNCTION);
  lua_pushvalue(state, 2);
  lua_pushcclosure(state, guarded_handler, 1);
  lua_replace(state, 2);
  lua_pushboolean(state, 1);
  lua_pushvalue(state, 1);
  lua_rotate(state, 3, 2);
  auto const status = lua_pcall(state, arguments - 2, LUA_MULTRET, 2);
  if (status != LUA_OK) {
    return protected_call_failed(state, status);
  }
  return lua_gettop(state) - 2;
}

// Pushes the text `tostring` gives the value at @p index: `__tostring` if it has one, the type name alone for a
// table, function, thread or userdata (never an address), and Lua's own text for everything else.
auto push_safe_text(lua_State* state, int index) -> void {
  index = lua_absindex(state, index);
  if (luaL_callmeta(state, index, "__tostring")) {
    if (lua_isstring(state, -1) == 0) {
      luaL_error(state, "'__tostring' must return a string");
    }
    return;
  }
  switch (lua_type(state, index)) {
  case LUA_TLIGHTUSERDATA:
    lua_pushstring(state, lua_touserdata(state, index) == std::addressof(json_null_sentinel) ? "null" : "userdata");
    return;
  case LUA_TTABLE:
  case LUA_TFUNCTION:
  case LUA_TTHREAD:
  case LUA_TUSERDATA:
    lua_pushstring(state, luaL_typename(state, index));
    return;
  default:
    luaL_tolstring(state, index, nullptr);
    return;
  }
}

auto safe_tostring(lua_State* state) -> int {
  luaL_checkany(state, 1);
  push_safe_text(state, 1);
  return 1;
}

auto is_reference(lua_State* state, int index) noexcept -> bool {
  switch (lua_type(state, index)) {
  case LUA_TTABLE:
  case LUA_TFUNCTION:
  case LUA_TTHREAD:
  case LUA_TUSERDATA:
  case LUA_TLIGHTUSERDATA:
    return true;
  default:
    return false;
  }
}

// `string.format`, but `%s` renders a reference value as `tostring` does and `%p` is refused. Each `%s` argument
// is replaced before the stock function formats, so it never sees a value it would render with an address.
auto safe_format(lua_State* state) -> int {
  auto       length    = std::size_t{};
  auto const text      = std::string_view(luaL_checklstring(state, 1, &length), length);
  auto const arguments = lua_gettop(state);
  auto       argument  = 1;
  for (auto index = std::size_t{}; index < text.size(); ++index) {
    if (text[index] != '%') {
      continue;
    }
    ++index;
    if (index < text.size() && text[index] == '%') {
      continue;
    }
    while (index < text.size() && std::string_view("-+ #0123456789.").contains(text[index])) {
      ++index;
    }
    if (index >= text.size()) {
      break;
    }
    ++argument;
    if (text[index] == 'p') {
      return luaL_error(state, "string.format: '%%p' is not available in workflows");
    }
    if (text[index] == 's' && argument <= arguments && is_reference(state, argument)) {
      push_safe_text(state, argument);
      lua_replace(state, argument);
    }
  }
  lua_getfield(state, LUA_REGISTRYINDEX, string_format_key);
  lua_insert(state, 1);
  lua_call(state, arguments, 1);
  return 1;
}

// `setmetatable`, refusing the metamethods whose effect depends on when the collector runs.
auto safe_setmetatable(lua_State* state) -> int {
  auto const kind = lua_type(state, 2);
  luaL_checktype(state, 1, LUA_TTABLE);
  luaL_argexpected(state, kind == LUA_TNIL || kind == LUA_TTABLE, 2, "nil or table");
  if (kind == LUA_TTABLE) {
    for (auto const* field : {"__gc", "__mode"}) {
      lua_pushstring(state, field);
      auto const present = lua_rawget(state, 2) != LUA_TNIL;
      lua_pop(state, 1);
      if (present) {
        return luaL_error(state, "setmetatable: a metatable with %s is not allowed in workflows", field);
      }
    }
  }
  if (luaL_getmetafield(state, 1, "__metatable") != LUA_TNIL) {
    return luaL_error(state, "cannot change a protected metatable");
  }
  lua_settop(state, 2);
  lua_setmetatable(state, 1);
  return 1;
}

// ---- Sorted iteration -----------------------------------------------------------------------------------------

// A table key in the order `pairs` and `next` visit: numbers by value, then strings by their bytes, then
// booleans. Reference keys have no place in it, because Lua hashes them by address.
struct sorted_key {
  int         rank_{};
  bool        integer_{};
  lua_Integer whole_{};
  double      real_{};
  std::string text_{};
  bool        flag_{};
};

constexpr auto unordered_key_message = "%s: a table, function or userdata key has no order that is the same on every evaluation";

auto make_sorted_key(lua_State* state, int index, char const* function) -> sorted_key {
  switch (lua_type(state, index)) {
  case LUA_TNUMBER:
    if (lua_isinteger(state, index) != 0) {
      return sorted_key{.rank_ = 0, .integer_ = true, .whole_ = lua_tointeger(state, index)};
    }
    return sorted_key{.rank_ = 0, .real_ = static_cast<double>(lua_tonumber(state, index))};
  case LUA_TSTRING: {
    auto       length = std::size_t{};
    auto const text   = lua_tolstring(state, index, &length);
    return sorted_key{.rank_ = 1, .text_ = std::string(text, length)};
  }
  case LUA_TBOOLEAN:
    return sorted_key{.rank_ = 2, .flag_ = lua_toboolean(state, index) != 0};
  default:
    luaL_error(state, unordered_key_message, function);
    return {};
  }
}

// Compares an integer with a float exactly: -1, 0 or 1. A key is never NaN.
auto compare_mixed(lua_Integer whole, double real) noexcept -> int {
  if (real >= 0x1p63) {
    return -1;
  }
  if (real < -0x1p63) {
    return 1;
  }
  auto const floor = std::floor(real);
  auto const lower = static_cast<lua_Integer>(floor);
  if (whole != lower) {
    return whole < lower ? -1 : 1;
  }
  return real > floor ? -1 : 0;
}

auto key_less(sorted_key const& left, sorted_key const& right) noexcept -> bool {
  if (left.rank_ != right.rank_) {
    return left.rank_ < right.rank_;
  }
  switch (left.rank_) {
  case 0:
    if (left.integer_ && right.integer_) {
      return left.whole_ < right.whole_;
    }
    if (!left.integer_ && !right.integer_) {
      return left.real_ < right.real_;
    }
    return left.integer_ ? compare_mixed(left.whole_, right.real_) < 0 : compare_mixed(right.whole_, left.real_) > 0;
  case 1:
    // std::string compares chars as unsigned char, so this is byte order, never the locale's collation.
    return left.text_ < right.text_;
  default:
    return !left.flag_ && right.flag_;
  }
}

auto push_sorted_key(lua_State* state, sorted_key const& key) -> void {
  switch (key.rank_) {
  case 0:
    if (key.integer_) {
      lua_pushinteger(state, key.whole_);
    } else {
      lua_pushnumber(state, static_cast<lua_Number>(key.real_));
    }
    return;
  case 1:
    lua_pushlstring(state, key.text_.data(), key.text_.size());
    return;
  default:
    lua_pushboolean(state, key.flag_ ? 1 : 0);
    return;
  }
}

// Iterates the snapshot in upvalue 1 from the position in upvalue 2, skipping keys whose value is now nil.
auto sorted_iterator(lua_State* state) -> int {
  auto position = lua_tointeger(state, lua_upvalueindex(2));
  while (true) {
    ++position;
    if (lua_rawgeti(state, lua_upvalueindex(1), position) == LUA_TNIL) {
      return 1;
    }
    lua_pushvalue(state, -1);
    if (lua_rawget(state, 1) != LUA_TNIL) {
      lua_pushinteger(state, position);
      lua_replace(state, lua_upvalueindex(2));
      return 2;
    }
    lua_pop(state, 2);
  }
}

// `pairs`: `__pairs` if the value has one; otherwise a sorted snapshot of the keys, charged one instruction each.
auto sorted_pairs(lua_State* state) -> int {
  luaL_checkany(state, 1);
  if (luaL_getmetafield(state, 1, "__pairs") != LUA_TNIL) {
    lua_pushvalue(state, 1);
    lua_call(state, 1, 3);
    return 3;
  }
  luaL_checktype(state, 1, LUA_TTABLE);
  auto keys = std::vector<sorted_key>{};
  lua_pushnil(state);
  while (lua_next(state, 1) != 0) {
    lua_pop(state, 1);
    keys.push_back(make_sorted_key(state, -1, "pairs"));
  }
  charge(state, keys.size());
  std::ranges::sort(keys, key_less);
  lua_createtable(state, static_cast<int>(std::min<std::size_t>(keys.size(), std::numeric_limits<int>::max())), 0);
  auto position = lua_Integer{};
  for (auto const& key : keys) {
    push_sorted_key(state, key);
    lua_rawseti(state, -2, ++position);
  }
  lua_pushinteger(state, 0);
  lua_pushcclosure(state, sorted_iterator, 2);
  lua_pushvalue(state, 1);
  lua_pushnil(state);
  return 3;
}

// `next`: the smallest key greater than the given one (or the smallest, given nil), found by scanning every key
// and charged one instruction per key.
auto sorted_next(lua_State* state) -> int {
  luaL_checktype(state, 1, LUA_TTABLE);
  lua_settop(state, 2);
  auto after = std::optional<sorted_key>{};
  if (!lua_isnil(state, 2)) {
    after = make_sorted_key(state, 2, "next");
  }
  auto best  = std::optional<sorted_key>{};
  auto count = std::uint64_t{};
  lua_pushnil(state);
  while (lua_next(state, 1) != 0) {
    lua_pop(state, 1);
    ++count;
    auto key = make_sorted_key(state, -1, "next");
    if ((!after || key_less(*after, key)) && (!best || key_less(key, *best))) {
      best = std::move(key);
    }
  }
  charge(state, count);
  if (!best) {
    lua_pushnil(state);
    return 1;
  }
  push_sorted_key(state, *best);
  lua_pushvalue(state, -1);
  lua_rawget(state, 1);
  return 2;
}

// ---- json ------------------------------------------------------------------------------------------------------

auto push_marks(lua_State* state) -> void {
  lua_getfield(state, LUA_REGISTRYINDEX, json_marks_key);
}

auto mark(lua_State* state, int index, lua_Integer kind) -> void {
  index = lua_absindex(state, index);
  push_marks(state);
  lua_pushvalue(state, index);
  lua_pushinteger(state, kind);
  lua_rawset(state, -3);
  lua_pop(state, 1);
}

auto mark_of(lua_State* state, int index) -> lua_Integer {
  index = lua_absindex(state, index);
  push_marks(state);
  lua_pushvalue(state, index);
  lua_rawget(state, -2);
  auto const kind = lua_tointeger(state, -1);
  lua_pop(state, 2);
  return kind;
}

auto push_json(lua_State* state, json::value element) -> void {
  luaL_checkstack(state, 4, "json.decode: the value nests too deeply");
  switch (element.type()) {
  case json::value_type::object: {
    auto const members = *element.get_object();
    lua_createtable(state, 0, static_cast<int>(std::min<std::size_t>(members.size(), std::numeric_limits<int>::max())));
    for (auto const member : members) {
      lua_pushlstring(state, member.key_.data(), member.key_.size());
      push_json(state, member.value_);
      lua_rawset(state, -3);
    }
    return;
  }
  case json::value_type::array: {
    auto const elements = *element.get_array();
    lua_createtable(state, static_cast<int>(std::min<std::size_t>(elements.size(), std::numeric_limits<int>::max())), 0);
    auto position = lua_Integer{1};
    for (auto const item : elements) {
      push_json(state, item);
      lua_rawseti(state, -2, position++);
    }
    mark(state, -1, json_array_mark);
    return;
  }
  case json::value_type::string: {
    auto const text = *element.get<std::string_view>();
    lua_pushlstring(state, text.data(), text.size());
    return;
  }
  case json::value_type::signed_integer:
    lua_pushinteger(state, static_cast<lua_Integer>(*element.get<std::int64_t>()));
    return;
  case json::value_type::unsigned_integer:
    luaL_error(state, "json.decode: an integer is outside the signed 64-bit range");
    return;
  case json::value_type::floating:
    lua_pushnumber(state, static_cast<lua_Number>(*element.get<double>()));
    return;
  case json::value_type::boolean:
    lua_pushboolean(state, *element.get<bool>() ? 1 : 0);
    return;
  case json::value_type::null:
    lua_pushlightuserdata(state, std::addressof(json_null_sentinel));
    return;
  }
}

auto json_decode(lua_State* state) -> int {
  auto       length = std::size_t{};
  auto const text   = std::string_view(luaL_checklstring(state, 1, &length), length);
  auto       parsed = json::document::parse(text);
  if (!parsed) {
    auto const message = std::string(parsed.error().message());
    return luaL_error(state, "json.decode: %s", message.c_str());
  }
  push_json(state, parsed->root());
  return 1;
}

auto valid_utf8(std::string_view value) noexcept -> bool {
  auto index = std::size_t{};
  while (index < value.size()) {
    auto const lead      = static_cast<unsigned char>(value[index]);
    auto       width     = std::size_t{};
    auto       codepoint = std::uint32_t{};
    if (lead <= 0x7fU) {
      width     = 1U;
      codepoint = lead;
    } else if (lead >= 0xc2U && lead <= 0xdfU) {
      width     = 2U;
      codepoint = lead & 0x1fU;
    } else if (lead >= 0xe0U && lead <= 0xefU) {
      width     = 3U;
      codepoint = lead & 0x0fU;
    } else if (lead >= 0xf0U && lead <= 0xf4U) {
      width     = 4U;
      codepoint = lead & 0x07U;
    } else {
      return false;
    }
    if (index + width > value.size()) {
      return false;
    }
    for (auto offset = std::size_t{1}; offset < width; ++offset) {
      auto const continuation = static_cast<unsigned char>(value[index + offset]);
      if ((continuation & 0xc0U) != 0x80U) {
        return false;
      }
      codepoint = (codepoint << 6U) | (continuation & 0x3fU);
    }
    if ((width == 2U && codepoint < 0x80U) || (width == 3U && codepoint < 0x800U) || (width == 4U && codepoint < 0x10000U) ||
        codepoint > 0x10ffffU || (codepoint >= 0xd800U && codepoint <= 0xdfffU)) {
      return false;
    }
    index += width;
  }
  return true;
}

// Canonical JSON text for one Lua value: no whitespace, object keys sorted by their bytes, integers as
// integers, floats in shortest round-trip form with a `.` or an exponent.
class encoder {
  lua_State*  _state;
  std::string _out;
  std::size_t _limit;

  auto grew() -> void {
    if (_out.size() > _limit) {
      // Bigger than the evaluation may hold: the memory limit, which no `pcall` catches.
      control_of(_state).unwinding_ = unwind::memory;
      luaL_error(_state, "json.encode: the result exceeds the workflow memory limit");
    }
  }

  auto append_string(std::string_view text) -> void {
    if (!valid_utf8(text)) {
      luaL_error(_state, "json.encode: a string is not valid UTF-8");
    }
    json::writer quoted;
    quoted.value(text);
    // A lone string can't misuse the writer, so the fallback is unreachable.
    _out += quoted.finish().value_or(std::string{"\"\""});
    grew();
  }

  auto append_number(int index) -> void {
    auto digits = std::array<char, 32>{};
    if (lua_isinteger(_state, index) != 0) {
      auto const written = std::to_chars(digits.data(), digits.data() + digits.size(), lua_tointeger(_state, index));
      _out.append(digits.data(), written.ptr);
      return;
    }
    auto const number = static_cast<double>(lua_tonumber(_state, index));
    if (!std::isfinite(number)) {
      luaL_error(_state, "json.encode: a number is not finite");
    }
    auto const written = std::to_chars(digits.data(), digits.data() + digits.size(), number);
    auto const text    = std::string_view(digits.data(), written.ptr);
    _out += text;
    if (!text.contains('.') && !text.contains('e')) {
      _out += ".0";
    }
  }

  auto append_table(int index, std::size_t depth) -> void {
    auto const kind          = mark_of(_state, index);
    auto       count         = std::size_t{};
    auto       strings       = std::vector<std::string>{};
    auto       positive_ints = std::size_t{};
    auto       largest       = lua_Integer{};
    lua_pushnil(_state);
    while (lua_next(_state, index) != 0) {
      ++count;
      if (lua_type(_state, -2) == LUA_TSTRING) {
        auto       length = std::size_t{};
        auto const key    = lua_tolstring(_state, -2, &length);
        strings.emplace_back(key, length);
      } else if (lua_isinteger(_state, -2) != 0 && lua_tointeger(_state, -2) >= 1) {
        ++positive_ints;
        largest = std::max(largest, lua_tointeger(_state, -2));
      }
      lua_pop(_state, 1);
    }
    auto const sequence = positive_ints == count && std::cmp_equal(largest, count);
    auto const keyed    = strings.size() == count;
    auto       as_array = false;
    if (kind == json_array_mark) {
      if (!sequence) {
        luaL_error(_state, "json.encode: a table marked as an array has keys other than 1..n");
      }
      as_array = true;
    } else if (kind == json_object_mark) {
      if (!keyed) {
        luaL_error(_state, "json.encode: a table marked as an object has a key that is not a string");
      }
    } else if (count == 0U || keyed) {
      as_array = false;
    } else if (sequence) {
      as_array = true;
    } else if (positive_ints == count) {
      luaL_error(_state, "json.encode: a table with integer keys is not a sequence 1..n");
    } else if (strings.empty() && positive_ints == 0U) {
      luaL_error(_state, "json.encode: a table has a key that is neither a string nor a positive integer");
    } else {
      luaL_error(_state, "json.encode: a table mixes keys and is neither an array nor an object");
    }

    if (as_array) {
      _out += '[';
      for (auto position = std::size_t{1}; position <= count; ++position) {
        if (position > 1U) {
          _out += ',';
        }
        lua_rawgeti(_state, index, static_cast<lua_Integer>(position));
        append(lua_gettop(_state), depth + 1U);
        lua_pop(_state, 1);
      }
      _out += ']';
      grew();
      return;
    }
    std::ranges::sort(strings);
    _out += '{';
    for (auto const& key : strings) {
      if (&key != strings.data()) {
        _out += ',';
      }
      append_string(key);
      _out += ':';
      lua_pushlstring(_state, key.data(), key.size());
      lua_rawget(_state, index);
      append(lua_gettop(_state), depth + 1U);
      lua_pop(_state, 1);
    }
    _out += '}';
    grew();
  }

public:
  encoder(lua_State* state, std::size_t limit) : _state(state), _limit(limit) {
  }

  auto append(int index, std::size_t depth) -> void {
    luaL_checkstack(_state, 4, "json.encode: the value nests too deeply");
    switch (lua_type(_state, index)) {
    case LUA_TBOOLEAN:
      _out += lua_toboolean(_state, index) != 0 ? "true" : "false";
      return;
    case LUA_TNUMBER:
      append_number(index);
      return;
    case LUA_TSTRING: {
      auto       length = std::size_t{};
      auto const text   = lua_tolstring(_state, index, &length);
      append_string(std::string_view(text, length));
      return;
    }
    case LUA_TLIGHTUSERDATA:
      if (lua_touserdata(_state, index) == std::addressof(json_null_sentinel)) {
        _out += "null";
        return;
      }
      break;
    case LUA_TTABLE:
      if (depth >= json_max_depth) {
        luaL_error(_state, "json.encode: the value nests deeper than %d levels", static_cast<int>(json_max_depth));
      }
      append_table(index, depth);
      return;
    case LUA_TNIL:
      luaL_error(_state, "json.encode: nil is not a JSON value; use json.null");
      return;
    default:
      break;
    }
    luaL_error(_state, "json.encode: a %s is not a JSON value", luaL_typename(_state, index));
  }

  [[nodiscard]] auto text() const -> std::string const& {
    return _out;
  }
};

auto json_encode(lua_State* state) -> int {
  luaL_checkany(state, 1);
  lua_settop(state, 1);
  encoder canonical(state, control_of(state).memory_limit_);
  canonical.append(1, 0);
  lua_pushlstring(state, canonical.text().data(), canonical.text().size());
  return 1;
}

auto json_mark(lua_State* state, lua_Integer kind) -> int {
  luaL_checktype(state, 1, LUA_TTABLE);
  lua_settop(state, 1);
  mark(state, 1, kind);
  return 1;
}

auto json_array(lua_State* state) -> int {
  return json_mark(state, json_array_mark);
}

auto json_object(lua_State* state) -> int {
  return json_mark(state, json_object_mark);
}

// Opens one standard library without making it global, leaving its table on the stack.
auto open_library(lua_State* state, char const* name, lua_CFunction opener) -> int {
  luaL_requiref(state, name, opener, 0);
  return lua_gettop(state);
}

} // namespace

auto attach(lua_State* state, control& evaluation) noexcept -> void {
  *static_cast<control**>(lua_getextraspace(state)) = std::addressof(evaluation);
}

auto control_of(lua_State* state) noexcept -> control& {
  return **static_cast<control**>(lua_getextraspace(state));
}

auto raise_budget(lua_State* state) -> int {
  control_of(state).unwinding_ = unwind::budget;
  return luaL_error(state, "workflow instruction limit exceeded");
}

auto raise_boundary(lua_State* state, void const* sentinel) -> int {
  auto& evaluation = control_of(state);
  if (evaluation.unwinding_ == unwind::none) {
    evaluation.unwinding_ = unwind::boundary;
    evaluation.boundary_  = sentinel;
  }
  // Raised as an opaque light userdata; the evaluation reads `boundary_`, not the error value.
  lua_pushlightuserdata(state, const_cast<void*>(sentinel));
  return lua_error(state);
}

auto refuse_while_unwinding(lua_State* state, char const* function) -> void {
  if (control_of(state).unwinding_ != unwind::none) {
    luaL_error(state, "%s cannot be called while the evaluation is stopping", function);
  }
}

auto charge(lua_State* state, std::uint64_t instructions) -> void {
  auto& evaluation = control_of(state);
  if (evaluation.remaining_instructions_ <= instructions) {
    raise_budget(state);
  }
  evaluation.remaining_instructions_ -= instructions;
}

auto instruction_hook(lua_State* state, lua_Debug* /*debug*/) -> void {
  auto& evaluation = control_of(state);
  if (evaluation.unwinding_ == unwind::none && evaluation.cancellation_.stop_requested()) {
    evaluation.unwinding_ = unwind::stopped;
    luaL_error(state, "the attempt was stopped");
  }
  charge(state, hook_granularity);
}

auto push_json_text(lua_State* state, std::string_view text, char const* context) -> void {
  auto parsed = json::document::parse(text);
  if (!parsed) {
    auto const message = std::string(parsed.error().message());
    luaL_error(state, "%s: %s", context, message.c_str());
    return;
  }
  push_json(state, parsed->root());
}

auto encode_json_value(lua_State* state, int index) -> std::string {
  auto const absolute = lua_absindex(state, index);
  lua_pushcfunction(state, json_encode);
  lua_pushvalue(state, absolute);
  lua_call(state, 1, 1);
  auto        length  = std::size_t{};
  auto const* text    = lua_tolstring(state, -1, &length);
  auto        encoded = std::string(text, length);
  lua_pop(state, 1);
  return encoded;
}

namespace {

// `hash.sha256(text)`: the SHA-256 of the string's bytes, as lowercase hexadecimal. A number is no string here.
auto hash_sha256(lua_State* state) -> int {
  luaL_checktype(state, 1, LUA_TSTRING);
  std::size_t length{};
  auto const* bytes = lua_tolstring(state, 1, &length);
  // The C++ string is gone before Lua allocates, so a memory error jumps over nothing.
  char digest[64];
  std::ranges::copy(crypto::sha256_hex(std::string_view{bytes, length}), digest);
  lua_pushlstring(state, digest, sizeof digest);
  return 1;
}

} // namespace

auto open_hash(lua_State* state) -> int {
  lua_createtable(state, 0, 1);
  push_metered(state, hash_sha256);
  lua_setfield(state, -2, "sha256");
  lua_setglobal(state, "hash");
  return 0;
}

auto open_v5(lua_State* state) -> int {
  // The base library writes straight into the global table; everything not on the list is removed below.
  luaL_requiref(state, LUA_GNAME, luaopen_base, 1);
  lua_pop(state, 1);
  lua_pushglobaltable(state);
  auto const globals = lua_gettop(state);

  lua_newtable(state);
  auto const kept = lua_gettop(state);
  copy_metered(state, globals, base_functions);
  push_metered(state, sorted_pairs);
  lua_setfield(state, kept, "pairs");
  push_metered(state, sorted_next);
  lua_setfield(state, kept, "next");
  push_metered(state, safe_pcall);
  lua_setfield(state, kept, "pcall");
  push_metered(state, safe_xpcall);
  lua_setfield(state, kept, "xpcall");
  push_metered(state, safe_setmetatable);
  lua_setfield(state, kept, "setmetatable");
  push_metered(state, safe_tostring);
  lua_setfield(state, kept, "tostring");
  lua_getfield(state, globals, "_VERSION");
  lua_setfield(state, kept, "_VERSION");

  // Clear the global table, then copy back what was kept. Every key the base library set is a string.
  auto names = std::vector<std::string>{};
  lua_pushnil(state);
  while (lua_next(state, globals) != 0) {
    lua_pop(state, 1);
    names.emplace_back(lua_tostring(state, -1));
  }
  for (auto const& name : names) {
    lua_pushnil(state);
    lua_setfield(state, globals, name.c_str());
  }
  lua_pushnil(state);
  while (lua_next(state, kept) != 0) {
    lua_pushvalue(state, -2);
    lua_insert(state, -2);
    lua_rawset(state, globals);
  }
  lua_settop(state, globals);

  // string: the opened subset, the guarded format, and the string metatable pointed at the subset, so method
  // syntax reaches exactly what `string.*` does.
  auto const strings = open_library(state, LUA_STRLIBNAME, luaopen_string);
  lua_getfield(state, strings, "format");
  lua_setfield(state, LUA_REGISTRYINDEX, string_format_key);
  lua_newtable(state);
  copy_metered(state, strings, string_functions);
  push_metered(state, safe_format);
  lua_setfield(state, -2, "format");
  lua_pushliteral(state, "");
  lua_getmetatable(state, -1);
  lua_pushvalue(state, -3);
  lua_setfield(state, -2, "__index");
  lua_pop(state, 2);
  lua_setfield(state, globals, LUA_STRLIBNAME);
  lua_settop(state, globals);

  auto const tables = open_library(state, LUA_TABLIBNAME, luaopen_table);
  lua_newtable(state);
  copy_metered(state, tables, table_functions);
  lua_setfield(state, globals, LUA_TABLIBNAME);
  lua_settop(state, globals);

  auto const utf8 = open_library(state, LUA_UTF8LIBNAME, luaopen_utf8);
  lua_newtable(state);
  copy_metered(state, utf8, utf8_functions);
  lua_getfield(state, utf8, "charpattern");
  lua_setfield(state, -2, "charpattern");
  lua_setfield(state, globals, LUA_UTF8LIBNAME);
  lua_settop(state, globals);

  auto const math = open_library(state, LUA_MATHLIBNAME, luaopen_math);
  lua_newtable(state);
  copy_metered(state, math, math_functions);
  for (auto const* name : math_constants) {
    lua_getfield(state, math, name);
    lua_setfield(state, -2, name);
  }
  lua_setfield(state, globals, LUA_MATHLIBNAME);
  lua_settop(state, globals);

  // json, and the registry table that marks arrays and objects. Its keys are weak so a mark never keeps a table
  // alive; the engine sets that mode itself, past the `setmetatable` that refuses `__mode` to scripts.
  lua_newtable(state);
  lua_newtable(state);
  lua_pushliteral(state, "k");
  lua_setfield(state, -2, "__mode");
  lua_setmetatable(state, -2);
  lua_setfield(state, LUA_REGISTRYINDEX, json_marks_key);
  lua_newtable(state);
  push_metered(state, json_decode);
  lua_setfield(state, -2, "decode");
  push_metered(state, json_encode);
  lua_setfield(state, -2, "encode");
  push_metered(state, json_array);
  lua_setfield(state, -2, "array");
  push_metered(state, json_object);
  lua_setfield(state, -2, "object");
  lua_pushlightuserdata(state, std::addressof(json_null_sentinel));
  lua_setfield(state, -2, "null");
  lua_setfield(state, globals, "json");
  push_regex_table(state);
  lua_setfield(state, globals, "regex");
  lua_settop(state, 0);
  return 0;
}

} // namespace centurion::engine::lua::sandbox
/// @endcond
