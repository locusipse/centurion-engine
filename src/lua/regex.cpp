/**
 * @file
 * @brief Implements the `regex` table of `lua-5.5-v5`: regular expressions over RE2 (ADR-0008).
 *
 * The only unit that includes RE2. Matching is linear in the subject, and every function charges the instruction
 * budget itself, at ADR-0007's rate: one instruction per 16 bytes of subject scanned or text written, and 16
 * instructions per byte of pattern compiled. These functions are not wrapped by the generic byte meter.
 * @see centurion.engine.lua
 */
module;

#include <lauxlib.h>
#include <lua.h>
#include <re2/re2.h>

module centurion.engine.lua;

import :sandbox;
import std;

/// @cond internal
namespace centurion::engine::lua::sandbox {

struct regex_cache {
  // Oldest first. Shared, so a pattern evicted while a `gsub` callback runs stays alive until that `gsub` ends.
  std::vector<std::pair<std::string, std::shared_ptr<re2::RE2 const>>> patterns_;
};

auto regex_cache_deleter::operator()(regex_cache* cache) const noexcept -> void {
  delete cache;
}

namespace {

constexpr auto max_pattern_bytes  = std::size_t{4096};
constexpr auto max_pattern_memory = std::int64_t{1024 * 1024};
constexpr auto max_cached         = std::size_t{32};
constexpr auto compile_cost       = std::uint64_t{16};

auto charge_bytes(lua_State* state, std::size_t bytes) -> void {
  charge(state, std::max<std::uint64_t>(1U, (bytes + bytes_per_instruction - 1U) / bytes_per_instruction));
}

// The compiled pattern for @p text: from this evaluation's cache, or compiled (and charged) and cached, evicting the
// oldest beyond 32. A pattern that is too long or doesn't compile raises a catchable error.
auto compiled(lua_State* state, std::string_view text) -> std::shared_ptr<re2::RE2 const> {
  auto& evaluation = control_of(state);
  if (!evaluation.regexes_) {
    evaluation.regexes_.reset(new regex_cache{});
  }
  auto& patterns = evaluation.regexes_->patterns_;
  for (auto const& [source, pattern] : patterns) {
    if (source == text) {
      return pattern;
    }
  }
  if (text.size() > max_pattern_bytes) {
    luaL_error(state, "regex: a pattern is longer than %d bytes", static_cast<int>(max_pattern_bytes));
  }
  charge(state, std::max<std::uint64_t>(1U, compile_cost * text.size()));
  auto options = re2::RE2::Options{};
  options.set_max_mem(max_pattern_memory);
  options.set_log_errors(false);
  auto pattern = std::make_shared<re2::RE2 const>(text, options);
  if (!pattern->ok()) {
    auto const message = pattern->error();
    luaL_error(state, "regex: %s", message.c_str());
  }
  if (patterns.size() >= max_cached) {
    patterns.erase(patterns.begin());
  }
  patterns.emplace_back(std::string(text), pattern);
  return pattern;
}

auto check_text(lua_State* state, int index) -> std::string_view {
  auto       length = std::size_t{};
  auto const data   = luaL_checklstring(state, index, &length);
  return {data, length};
}

// A 1-based start position, as `string.find` reads `init`, as a 0-based offset; past the end means no match.
auto start_offset(lua_State* state, int index, std::size_t length) -> std::optional<std::size_t> {
  auto init = luaL_optinteger(state, index, 1);
  if (init < 0) {
    init = std::cmp_greater(-init, length) ? 1 : static_cast<lua_Integer>(length) + init + 1;
  } else if (init == 0) {
    init = 1;
  }
  if (std::cmp_greater(init, length + 1U)) {
    return std::nullopt;
  }
  return static_cast<std::size_t>(init - 1);
}

// One search of @p subject from @p from: the whole match and each group, charged for the bytes it scanned. RE2
// sees the text before @p from as context, so `^` and `\b` read it.
struct search {
  std::vector<std::string_view> groups_;
  bool                          found_{};

  search(lua_State* state, re2::RE2 const& pattern, std::string_view subject, std::size_t from)
      : groups_(static_cast<std::size_t>(pattern.NumberOfCapturingGroups()) + 1U) {
    found_ = pattern.Match(subject, from, subject.size(), re2::RE2::UNANCHORED, groups_.data(), static_cast<int>(groups_.size()));
    charge_bytes(state, (found_ ? end(subject) : subject.size()) - from);
  }

  [[nodiscard]] auto begin(std::string_view subject) const -> std::size_t {
    return static_cast<std::size_t>(groups_[0].data() - subject.data());
  }
  [[nodiscard]] auto end(std::string_view subject) const -> std::size_t {
    return begin(subject) + groups_[0].size();
  }
};

// Pushes a group: its text, or false when the group didn't take part in the match.
auto push_group(lua_State* state, std::string_view group) -> void {
  if (group.data() == nullptr) {
    lua_pushboolean(state, 0);
  } else {
    lua_pushlstring(state, group.data(), group.size());
  }
}

// Pushes the captures, or the whole match when the pattern has none. Returns how many.
auto push_captures(lua_State* state, search const& match) -> int {
  auto const groups = match.groups_.size() - 1U;
  if (groups == 0U) {
    push_group(state, match.groups_[0]);
    return 1;
  }
  luaL_checkstack(state, static_cast<int>(groups), "regex: too many captures");
  for (auto index = std::size_t{1}; index <= groups; ++index) {
    push_group(state, match.groups_[index]);
  }
  return static_cast<int>(groups);
}

// The offset after one UTF-8 character at @p offset, or one byte on for an invalid lead byte.
auto next_character(std::string_view subject, std::size_t offset) -> std::size_t {
  ++offset;
  while (offset < subject.size() && (static_cast<unsigned char>(subject[offset]) & 0xc0U) == 0x80U) {
    ++offset;
  }
  return offset;
}

// The next match at or after @p from that isn't an empty match where the previous one ended, as Lua's `gmatch` and
// `gsub` skip one.
auto next_match(lua_State* state, re2::RE2 const& pattern, std::string_view subject, std::size_t from,
                std::optional<std::size_t> last_end) -> std::optional<search> {
  while (from <= subject.size()) {
    auto match = search(state, pattern, subject, from);
    if (!match.found_) {
      return std::nullopt;
    }
    if (last_end && match.groups_[0].empty() && match.begin(subject) == *last_end) {
      from = next_character(subject, match.begin(subject));
      continue;
    }
    return match;
  }
  return std::nullopt;
}

auto regex_find(lua_State* state) -> int {
  auto const subject = check_text(state, 1);
  auto const pattern = compiled(state, check_text(state, 2));
  auto const from    = start_offset(state, 3, subject.size());
  if (!from) {
    charge(state, 1);
    lua_pushnil(state);
    return 1;
  }
  auto const match = search(state, *pattern, subject, *from);
  if (!match.found_) {
    lua_pushnil(state);
    return 1;
  }
  lua_pushinteger(state, static_cast<lua_Integer>(match.begin(subject) + 1U));
  lua_pushinteger(state, static_cast<lua_Integer>(match.end(subject)));
  auto const groups = match.groups_.size() - 1U;
  luaL_checkstack(state, static_cast<int>(groups), "regex: too many captures");
  for (auto index = std::size_t{1}; index <= groups; ++index) {
    push_group(state, match.groups_[index]);
  }
  return 2 + static_cast<int>(groups);
}

auto regex_match(lua_State* state) -> int {
  auto const subject = check_text(state, 1);
  auto const pattern = compiled(state, check_text(state, 2));
  auto const from    = start_offset(state, 3, subject.size());
  if (!from) {
    charge(state, 1);
    lua_pushnil(state);
    return 1;
  }
  auto const match = search(state, *pattern, subject, *from);
  if (!match.found_) {
    lua_pushnil(state);
    return 1;
  }
  return push_captures(state, match);
}

// gmatch's iterator. Upvalues: subject, pattern text, next offset, end of the last match (or false).
auto regex_gmatch_step(lua_State* state) -> int {
  auto       length  = std::size_t{};
  auto const data    = lua_tolstring(state, lua_upvalueindex(1), &length);
  auto const subject = std::string_view(data, length);
  auto       size    = std::size_t{};
  auto const source  = lua_tolstring(state, lua_upvalueindex(2), &size);
  auto const pattern = compiled(state, std::string_view(source, size));
  auto const from    = static_cast<std::size_t>(lua_tointeger(state, lua_upvalueindex(3)));
  auto       last    = std::optional<std::size_t>{};
  if (lua_isinteger(state, lua_upvalueindex(4)) != 0) {
    last = static_cast<std::size_t>(lua_tointeger(state, lua_upvalueindex(4)));
  }
  auto const match = next_match(state, *pattern, subject, from, last);
  if (!match) {
    lua_pushinteger(state, static_cast<lua_Integer>(subject.size() + 1U));
    lua_replace(state, lua_upvalueindex(3));
    return 0;
  }
  auto const end = match->end(subject);
  lua_pushinteger(state, static_cast<lua_Integer>(end));
  lua_replace(state, lua_upvalueindex(3));
  lua_pushinteger(state, static_cast<lua_Integer>(end));
  lua_replace(state, lua_upvalueindex(4));
  return push_captures(state, *match);
}

auto regex_gmatch(lua_State* state) -> int {
  check_text(state, 1);
  compiled(state, check_text(state, 2));
  charge(state, 1);
  lua_settop(state, 2);
  lua_pushinteger(state, 0);
  lua_pushboolean(state, 0);
  lua_pushcclosure(state, regex_gmatch_step, 4);
  return 1;
}

// Appends what one match is replaced with to @p out. The replacement is argument 3.
auto append_replacement(lua_State* state, search const& match, std::string& out) -> void {
  auto const whole = match.groups_[0];
  switch (lua_type(state, 3)) {
  case LUA_TSTRING:
  case LUA_TNUMBER: {
    auto       length      = std::size_t{};
    auto const data        = lua_tolstring(state, 3, &length);
    auto const replacement = std::string_view(data, length);
    for (auto index = std::size_t{}; index < replacement.size(); ++index) {
      if (replacement[index] != '\\') {
        out += replacement[index];
        continue;
      }
      ++index;
      if (index >= replacement.size()) {
        luaL_error(state, "regex.gsub: a replacement ends with '\\'");
      }
      auto const escaped = replacement[index];
      if (escaped == '\\') {
        out += '\\';
      } else if (escaped >= '0' && escaped <= '9') {
        auto const group = static_cast<std::size_t>(escaped - '0');
        if (group >= match.groups_.size()) {
          luaL_error(state, "regex.gsub: the replacement names group %d, which the pattern doesn't have",
                     static_cast<int>(group));
        }
        out += match.groups_[group];
      } else {
        luaL_error(state, "regex.gsub: invalid escape '\\%c' in a replacement", escaped);
      }
    }
    return;
  }
  case LUA_TTABLE:
    lua_pushlstring(state, whole.data(), whole.size());
    lua_gettable(state, 3);
    break;
  case LUA_TFUNCTION: {
    lua_pushvalue(state, 3);
    auto const arguments = push_captures(state, match);
    lua_call(state, arguments, 1);
    break;
  }
  default:
    luaL_typeerror(state, 3, "string, table or function");
  }
  if (lua_toboolean(state, -1) == 0) {
    out += whole;
  } else if (lua_isstring(state, -1) != 0) {
    auto       length = std::size_t{};
    auto const data   = lua_tolstring(state, -1, &length);
    out.append(data, length);
  } else {
    luaL_error(state, "regex.gsub: invalid replacement value (a %s)", luaL_typename(state, -1));
  }
  lua_pop(state, 1);
}

auto regex_gsub(lua_State* state) -> int {
  auto const subject = check_text(state, 1);
  auto const pattern = compiled(state, check_text(state, 2));
  luaL_argexpected(state,
                   lua_type(state, 3) == LUA_TSTRING || lua_type(state, 3) == LUA_TNUMBER || lua_type(state, 3) == LUA_TTABLE ||
                       lua_type(state, 3) == LUA_TFUNCTION,
                   3, "string, table or function");
  auto const limit        = luaL_optinteger(state, 4, std::numeric_limits<lua_Integer>::max());
  auto const memory_limit = control_of(state).memory_limit_;
  auto       out          = std::string{};
  auto       copied       = std::size_t{};
  auto       last         = std::optional<std::size_t>{};
  auto       replaced     = lua_Integer{};
  while (replaced < limit) {
    auto const match = next_match(state, *pattern, subject, copied, last);
    if (!match) {
      break;
    }
    auto const begin = match->begin(subject);
    auto const end   = match->end(subject);
    out.append(subject.substr(copied, begin - copied));
    auto const before = out.size();
    append_replacement(state, *match, out);
    charge_bytes(state, out.size() - before);
    if (out.size() > memory_limit) {
      control_of(state).unwinding_ = unwind::memory;
      luaL_error(state, "regex.gsub: the result exceeds the workflow memory limit");
    }
    ++replaced;
    last = end;
    if (end == begin) {
      // An empty match copies the character after it, so the next search starts past it.
      if (end >= subject.size()) {
        copied = subject.size() + 1U;
        break;
      }
      auto const next = next_character(subject, end);
      out.append(subject.substr(end, next - end));
      copied = next;
    } else {
      copied = end;
    }
  }
  if (copied < subject.size()) {
    out.append(subject.substr(copied));
  }
  if (out.size() > memory_limit) {
    control_of(state).unwinding_ = unwind::memory;
    luaL_error(state, "regex.gsub: the result exceeds the workflow memory limit");
  }
  lua_pushlstring(state, out.data(), out.size());
  lua_pushinteger(state, replaced);
  return 2;
}

auto regex_escape(lua_State* state) -> int {
  auto const text   = check_text(state, 1);
  auto const quoted = re2::RE2::QuoteMeta(text);
  charge_bytes(state, text.size() + quoted.size());
  lua_pushlstring(state, quoted.data(), quoted.size());
  return 1;
}

} // namespace

auto push_regex_table(lua_State* state) -> void {
  lua_createtable(state, 0, 5);
  lua_pushcfunction(state, regex_find);
  lua_setfield(state, -2, "find");
  lua_pushcfunction(state, regex_match);
  lua_setfield(state, -2, "match");
  lua_pushcfunction(state, regex_gmatch);
  lua_setfield(state, -2, "gmatch");
  lua_pushcfunction(state, regex_gsub);
  lua_setfield(state, -2, "gsub");
  lua_pushcfunction(state, regex_escape);
  lua_setfield(state, -2, "escape");
}

} // namespace centurion::engine::lua::sandbox
/// @endcond
