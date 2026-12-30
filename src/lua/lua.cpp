/**
 * @file
 * @brief Implements the sandboxed Lua workflow evaluator.
 *
 * The implementation constrains allocation and instruction use, exposes only the versioned durable host API, and
 * converts Lua decisions into `centurion.engine.workflow` evaluation results backed by store history.
 * @see centurion.engine.lua
 * @see centurion.engine.workflow
 */
module;

#include <cstdlib>
// Lua is compiled as C++ (see cmake/dependencies.cmake), so its API has C++ linkage
// and lua_error unwinds with an exception.
#include <lauxlib.h>
#include <lua.h>

module centurion.engine.lua;

import :sandbox;
import centurion.engine.async;
import centurion.engine.capability;
import centurion.engine.crypto;
import centurion.engine.extension;
import centurion.engine.store;
import centurion.engine.workflow;
import centurion.engine.json;
import std;

namespace centurion::engine::lua {
namespace {

static_assert(LUA_VERSION_NUM == 505, "centurion.engine.lua must be built against Lua 5.5");

using sandbox::hook_granularity;
constexpr auto workflow_hash_seed = 0x43454E54U;

// Whether @p api has what @p first added. The surfaces are declared in the order of their numbers, and each is a
// superset of the one before it, with one exception: `durable_v15` was released on top of `durable_v13` and keeps the
// functions it had then, so whatever is declared between the two (`durable_v14`) is not part of it. A surface after
// `durable_v15` states here what it stands on.
constexpr auto since(host_api api, host_api first) noexcept -> bool {
  if (api == host_api::durable_v15 && first != host_api::durable_v15) {
    return std::to_underlying(first) <= std::to_underlying(host_api::durable_v13);
  }
  return std::to_underlying(api) >= std::to_underlying(first);
}

// ---- `require` --------------------------------------------------------------------------------------------------

// Marks a module whose source is still running, so a cycle is named rather than recursing.
constinit char module_loading_sentinel{};

// `require(name)`: runs a module of the definition's frozen map once per evaluation and returns what it returned.
// Upvalue 1 is the definition's module list, upvalue 2 the per-evaluation table of loaded values.
auto require_module(lua_State* state) -> int {
  const auto* modules = static_cast<const std::vector<store::definition_module>*>(lua_touserdata(state, lua_upvalueindex(1)));
  std::size_t length  = 0;
  const auto* raw     = luaL_checklstring(state, 1, &length);
  const auto  name    = std::string_view(raw, length);
  lua_settop(state, 1);

  lua_pushvalue(state, 1);
  if (lua_rawget(state, lua_upvalueindex(2)) != LUA_TNIL) {
    if (lua_touserdata(state, -1) == static_cast<void*>(std::addressof(module_loading_sentinel))) {
      return luaL_error(state, "module '%s' is required while it is still loading (a require cycle)", raw);
    }
    return 1;
  }
  lua_pop(state, 1);

  const auto found = std::ranges::lower_bound(*modules, name, {}, &store::definition_module::name_);
  if (found == modules->end() || found->name_ != name) {
    return luaL_error(state, "module '%s' is not in this workflow's definition", raw);
  }

  lua_pushvalue(state, 1);
  lua_pushlightuserdata(state, std::addressof(module_loading_sentinel));
  lua_rawset(state, lua_upvalueindex(2));

  const auto* chunk = lua_pushfstring(state, "=%s", raw);
  if (const auto loaded = luaL_loadbufferx(state, found->source_.data(), found->source_.size(), chunk, "t"); loaded != LUA_OK) {
    if (loaded == LUA_ERRMEM) {
      return lua_error(state);
    }
    return luaL_error(state, "module '%s' does not load: %s", raw, lua_tostring(state, -1));
  }
  lua_pushvalue(state, 1);
  // Protected only to take the loading mark off before the error goes on: a failed module isn't cached, so a script
  // that catches the failure and requires it again sees the failure again, not a cycle. The same error object is
  // raised again, and an engine unwind (a durable boundary, the instruction budget, the memory limit) is tracked in
  // the evaluation, not the error, so it still ends the evaluation.
  if (lua_pcall(state, 1, 1, 0) != LUA_OK) {
    lua_pushvalue(state, 1);
    lua_pushnil(state);
    lua_rawset(state, lua_upvalueindex(2));
    return lua_error(state);
  }
  if (lua_isnil(state, -1)) {
    lua_pop(state, 1);
    lua_pushboolean(state, 1);
  }
  lua_pushvalue(state, 1);
  lua_pushvalue(state, -2);
  lua_rawset(state, lua_upvalueindex(2));
  return 1;
}

// Sets the global `require` over @p modules, which must outlive the evaluation.
auto install_require(lua_State* state, const std::vector<store::definition_module>& modules) -> void {
  lua_pushlightuserdata(state, const_cast<void*>(static_cast<const void*>(std::addressof(modules))));
  lua_newtable(state);
  lua_pushcclosure(state, require_module, 2);
  lua_setglobal(state, "require");
}

struct allocator_state {
  std::size_t used_{};
  std::size_t limit_{};
};

struct evaluation_state {
  host_api                                     api_{host_api::completion_v0}; // Set when the evaluation begins.
  std::string_view                             input_json_;
  std::span<const store::activity>             activities_;
  std::span<const store::interaction>          interactions_;
  std::vector<workflow::activity_command>      replayed_commands_;
  std::optional<workflow::activity_command>    activity_;
  std::vector<workflow::interaction_command>   replayed_interactions_;
  std::optional<workflow::interaction_command> interaction_;
  std::vector<workflow::replayed_command>      command_order_;
  std::set<std::string>                        command_keys_;
  std::size_t                                  activity_ordinal_{};
  std::size_t                                  interaction_ordinal_{};
  std::span<const workflow::liveness_decision> liveness_journal_;
  std::vector<workflow::liveness_decision>     replayed_liveness_;
  std::vector<workflow::liveness_decision>     liveness_decisions_;
  std::size_t                                  liveness_ordinal_{};
  std::optional<std::string>                   result_json_;
  std::optional<std::string>                   error_json_;
  const contract_resolver*                     contract_resolver_{};
  // Recorded groups and detached starts, consumed in order like activities.
  std::span<const workflow::recorded_child_group>    child_groups_{};
  std::span<const workflow::recorded_detached_start> detached_starts_{};
  std::vector<workflow::child_group_command>         replayed_children_{};
  std::optional<workflow::child_group_command>       children_{};
  std::vector<workflow::detached_start_command>      replayed_starts_{};
  std::optional<workflow::detached_start_command>    detached_start_{};
  std::size_t                                        group_ordinal_{};
  std::size_t                                        start_ordinal_{};
  // Item key to position in a recorded group's settled items, built on a group's first `child_result`.
  std::map<std::size_t, std::unordered_map<std::string_view, std::size_t>> settled_index_{};
  // `lua-5.5-v7` reads an options table as `workflow.activity`'s fourth argument.
  bool call_options_{};
  bool pool_uses_{}; // the options take `uses`
  // The slots the run can call, from `durable_v13`.
  std::span<const std::string> slots_{};
  // The Lua activities the run's own bundle names.
  std::span<const std::string> bundle_activities_{};
  // Recorded timers, consumed in order like activities.
  std::span<const workflow::recorded_timer> timers_{};
  std::vector<workflow::timer_command>      replayed_timers_{};
  std::optional<workflow::timer_command>    timer_{};
  std::size_t                               timer_ordinal_{};
  // Recorded receives, consumed in order like timers.
  std::span<const workflow::recorded_signal> signals_{};
  std::vector<workflow::signal_command>      replayed_signals_{};
  std::optional<workflow::signal_command>    signal_{};
  std::size_t                                signal_ordinal_{};
};

int activity_boundary_sentinel;
int activity_failure_sentinel;
int invalid_history_sentinel;
int contract_refused_sentinel;
int interaction_boundary_sentinel;
int interaction_pending_sentinel;
int interaction_failure_sentinel;
int children_boundary_sentinel;
int detached_boundary_sentinel;
int child_failure_sentinel;
int invalid_argument_sentinel;
int workflow_failed_sentinel;
int timer_boundary_sentinel;
int signal_boundary_sentinel;

auto valid_utf8(std::string_view value) noexcept -> bool {
  std::size_t index{};
  while (index < value.size()) {
    const auto    lead = static_cast<unsigned char>(value[index]);
    std::size_t   width{};
    std::uint32_t codepoint{};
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
    if (index + width > value.size())
      return false;
    for (std::size_t offset = 1U; offset < width; ++offset) {
      const auto continuation = static_cast<unsigned char>(value[index + offset]);
      if ((continuation & 0xc0U) != 0x80U)
        return false;
      codepoint = (codepoint << 6U) | (continuation & 0x3fU);
    }
    if ((width == 2U && codepoint < 0x80U) || (width == 3U && codepoint < 0x800U) || (width == 4U && codepoint < 0x10000U) ||
        codepoint > 0x10ffffU || (codepoint >= 0xd800U && codepoint <= 0xdfffU))
      return false;
    index += width;
  }
  return true;
}

auto parse_interaction_command(std::string_view command_key, std::string_view input)
    -> std::expected<workflow::interaction_command, std::string> {
  if (command_key.empty() || command_key.size() > 256U || !valid_utf8(command_key))
    return std::unexpected("interaction command key is invalid or exceeds its bound");
  if (command_key == store::held_start_command_key)
    return std::unexpected(
        std::format("interaction command key {} is reserved for the question of a held start", store::held_start_command_key));
  if (input.empty() || input.size() > 64U * 1024U || !valid_utf8(input))
    return std::unexpected("interaction specification is invalid or exceeds its bound");
  auto doc_exp = centurion::engine::json::document::parse(input);
  if (!doc_exp)
    return std::unexpected("interaction specification must be a JSON object");
  auto doc = std::move(*doc_exp);
  if (doc.root().type() != centurion::engine::json::value_type::object)
    return std::unexpected("interaction specification must be a JSON object");
  auto obj_result = doc.root().get_object();
  if (!obj_result)
    return std::unexpected("interaction specification must be a JSON object");
  auto&                      object = *obj_result;
  std::set<std::string_view> keys;
  for (const auto mem : object) {
    if (!keys.insert(mem.key_).second ||
        !std::ranges::contains(std::array<std::string_view, 5>{"version", "type", "prompt", "options", "expires_at"}, mem.key_))
      return std::unexpected("interaction specification contains duplicate or unknown fields");
  }
  if (!keys.contains("version") || !keys.contains("type") || !keys.contains("prompt"))
    return std::unexpected("interaction specification is incomplete");
  std::string_view type_text;
  std::string_view prompt;
  {
    auto vv = doc.at_pointer("/version").and_then([](centurion::engine::json::value v) { return v.get<std::uint64_t>(); });
    auto tv = doc.at_pointer("/type").and_then([](centurion::engine::json::value v) { return v.get<std::string_view>(); });
    auto pv = doc.at_pointer("/prompt").and_then([](centurion::engine::json::value v) { return v.get<std::string_view>(); });
    if (!vv || *vv != 1U || !tv || !pv || pv->empty() || pv->size() > 16U * 1024U || !valid_utf8(*pv))
      return std::unexpected("interaction specification fields are invalid or exceed their bounds");
    type_text = *tv;
    prompt    = *pv;
  }
  const auto type = type_text == "question"   ? std::optional{store::interaction_type::question}
                    : type_text == "approval" ? std::optional{store::interaction_type::approval}
                    : type_text == "choice"   ? std::optional{store::interaction_type::choice}
                                              : std::nullopt;
  if (!type)
    return std::unexpected("interaction type is unsupported");

  std::optional<std::string> options_json;
  std::vector<std::string>   decoded_options;
  if (keys.contains("options")) {
    if (*type != store::interaction_type::choice)
      return std::unexpected("interaction options are forbidden for this type");
    auto opt_res = doc.at_pointer("/options").and_then([](centurion::engine::json::value v) { return v.get_array(); });
    if (!opt_res)
      return std::unexpected("interaction choices must be an array");
    std::set<std::string> unique;
    for (const auto opt_elem : *opt_res) {
      auto decoded_res = opt_elem.get<std::string_view>();
      if (!decoded_res || decoded_res->empty() || decoded_res->size() > 1024U || !valid_utf8(*decoded_res) ||
          !unique.insert(std::string(*decoded_res)).second)
        return std::unexpected("interaction choices are invalid or exceed their bounds");
      decoded_options.emplace_back(*decoded_res);
    }
    if (decoded_options.empty() || decoded_options.size() > 64U)
      return std::unexpected("interaction choice count is invalid or exceeds its bound");
    // The writer's sticky error is unreachable: fixed structure with no non-finite
    // doubles, so finish() unwraps with a fallback no input reaches. Same below.
    centurion::engine::json::writer opts_out;
    opts_out.begin_array();
    for (const auto& opt : decoded_options) {
      opts_out.value(opt);
    }
    opts_out.end_array();
    options_json = opts_out.finish().value_or(std::string{});
  } else if (*type == store::interaction_type::choice) {
    return std::unexpected("choice interaction requires options");
  }

  std::optional<store::timestamp> expires_at;
  if (keys.contains("expires_at")) {
    auto expiry_res =
        doc.at_pointer("/expires_at").and_then([](centurion::engine::json::value v) { return v.get<std::int64_t>(); });
    if (!expiry_res)
      return std::unexpected("interaction expiry must be a signed epoch-millisecond integer");
    expires_at = store::timestamp(std::chrono::milliseconds(*expiry_res));
  }
  centurion::engine::json::writer spec_out;
  spec_out.begin_object();
  if (expires_at)
    spec_out.key("expires_at").value(static_cast<std::int64_t>(expires_at->time_since_epoch().count()));
  if (!decoded_options.empty()) {
    spec_out.key("options");
    spec_out.begin_array();
    for (const auto& opt : decoded_options) {
      spec_out.value(opt);
    }
    spec_out.end_array();
  }
  spec_out.key("prompt").value(prompt);
  spec_out.key("type").value(type_text);
  spec_out.key("version").value(std::int64_t{1});
  spec_out.end_object();
  auto spec = spec_out.finish().value_or(std::string{});
  if (spec.size() > 64U * 1024U)
    return std::unexpected("canonical interaction specification exceeds its bound");
  return workflow::interaction_command{.command_key_         = std::string(command_key),
                                       .interaction_version_ = 1,
                                       .type_                = *type,
                                       .prompt_              = std::string(prompt),
                                       .options_json_        = std::move(options_json),
                                       .spec_json_           = spec,
                                       .spec_sha256_         = crypto::sha256_hex(spec),
                                       .expires_at_          = expires_at};
}

auto limited_allocate(void* context, void* memory, std::size_t old_size, std::size_t new_size) noexcept -> void* {
  auto& allocator = *static_cast<allocator_state*>(context);
  if (!memory) {
    old_size = 0;
  }
  if (new_size == 0) {
    std::free(memory);
    allocator.used_ -= std::min(allocator.used_, old_size);
    return nullptr;
  }
  const auto growth = new_size > old_size ? new_size - old_size : 0U;
  if (growth > allocator.limit_ - std::min(allocator.limit_, allocator.used_)) {
    return nullptr;
  }
  auto* resized = std::realloc(memory, new_size);
  if (resized) {
    allocator.used_ -= std::min(allocator.used_, old_size);
    allocator.used_ += new_size;
  }
  return resized;
}

auto complete_workflow(lua_State* state) -> int {
  sandbox::refuse_while_unwinding(state, "workflow.complete");
  auto& evaluation = *static_cast<evaluation_state*>(lua_touserdata(state, lua_upvalueindex(1)));
  if (evaluation.result_json_) {
    return luaL_error(state, "workflow.complete may be called only once");
  }
  std::size_t length{};
  const auto* result = luaL_checklstring(state, 1, &length);
  evaluation.result_json_.emplace(result, length);
  return 0;
}

auto workflow_input(lua_State* state) -> int {
  sandbox::refuse_while_unwinding(state, "workflow.input");
  const auto& evaluation = *static_cast<evaluation_state*>(lua_touserdata(state, lua_upvalueindex(1)));
  lua_pushlstring(state, evaluation.input_json_.data(), evaluation.input_json_.size());
  return 1;
}

auto stop_evaluation(lua_State* state, int& sentinel) -> int {
  return sandbox::raise_boundary(state, std::addressof(sentinel));
}

// The bounds of a call's options.
constexpr std::int64_t max_call_attempts = 100;
constexpr std::int64_t max_call_ms       = 86'400'000;
constexpr std::int64_t min_timeout_ms    = 1'000;
constexpr std::size_t  max_non_retryable = 32;
constexpr std::size_t  max_code_bytes    = 128;

// The keys of an options table, or of its `retry` table, that aren't in @p allowed, sorted, so the message a
// script sees doesn't depend on the table's internal order.
auto unknown_keys(lua_State* state, int table, std::initializer_list<std::string_view> allowed) -> std::vector<std::string> {
  std::vector<std::string> unknown;
  lua_pushnil(state);
  while (lua_next(state, table) != 0) {
    lua_pop(state, 1);
    if (lua_type(state, -1) != LUA_TSTRING) {
      unknown.emplace_back("<non-string key>");
      continue;
    }
    std::size_t length{};
    const auto* key = lua_tolstring(state, -1, &length);
    if (std::ranges::find(allowed, std::string_view(key, length)) == allowed.end())
      unknown.emplace_back(key, length);
  }
  std::ranges::sort(unknown);
  return unknown;
}

// Reads the integer field @p name of the table at @p table into @p out when present, within [low, high].
auto integer_option(lua_State* state, int table, const char* name, std::int64_t low, std::int64_t high,
                    std::optional<std::int64_t>& out, std::string& message) -> bool {
  const auto type = lua_getfield(state, table, name);
  if (type == LUA_TNIL) {
    lua_pop(state, 1);
    return true;
  }
  int        exact{};
  const auto value = lua_tointegerx(state, -1, &exact);
  lua_pop(state, 1);
  if (type != LUA_TNUMBER || exact == 0 || value < low || value > high) {
    message = std::format("{} must be an integer from {} to {}", name, low, high);
    return false;
  }
  out = value;
  return true;
}

constexpr std::size_t  max_pools_per_call = 16;
constexpr std::int64_t max_slots_per_call = 1'000'000;

// Reads the options' `uses` table at @p index into @p out, sorted by pool.
auto pool_uses(lua_State* state, int index, std::vector<std::pair<std::string, std::int64_t>>& out, std::string& message)
    -> bool {
  if (!lua_istable(state, index)) {
    message = "uses must be a table of pool names to slots";
    return false;
  }
  const auto table = lua_absindex(state, index);
  lua_pushnil(state);
  while (lua_next(state, table) != 0) {
    if (lua_type(state, -2) != LUA_TSTRING) {
      message = "uses must be a table of pool names to slots";
      return false;
    }
    std::size_t length{};
    const auto* key  = lua_tolstring(state, -2, &length);
    const auto  name = std::string_view(key, length);
    if (!store::valid_pool_name(name)) {
      message = "a pool's name is 1 to 64 characters of a-z, 0-9, '_', '.' and '-'";
      return false;
    }
    int        exact{};
    const auto slots = lua_tointegerx(state, -1, &exact);
    if (lua_type(state, -1) != LUA_TNUMBER || exact == 0 || slots < 1 || slots > max_slots_per_call) {
      message = std::format("uses.{} must be an integer from 1 to {}", name, max_slots_per_call);
      return false;
    }
    out.emplace_back(name, slots);
    if (out.size() > max_pools_per_call) {
      message = std::format("uses names at most {} pools", max_pools_per_call);
      return false;
    }
    lua_pop(state, 1);
  }
  std::ranges::sort(out);
  return true;
}

// Turns `workflow.activity`'s options table at @p index into the canonical `schema_version: 2` retry policy
// document, with every field filled in and its keys in sorted order, so replay compares it exactly.
auto call_policy(lua_State* state, int index, bool takes_uses, std::string& policy, std::string& message) -> bool {
  if (!lua_istable(state, index)) {
    message = "the options must be a table";
    return false;
  }
  const auto options = lua_absindex(state, index);
  auto       unasked = takes_uses ? unknown_keys(state, options, {"retry", "attempt_timeout_ms", "timeout_ms", "uses"})
                                  : unknown_keys(state, options, {"retry", "attempt_timeout_ms", "timeout_ms"});
  if (!unasked.empty()) {
    message = std::format("unknown option {}", unasked.front());
    return false;
  }
  std::vector<std::pair<std::string, std::int64_t>> uses;
  if (takes_uses) {
    if (lua_getfield(state, options, "uses") != LUA_TNIL && !pool_uses(state, -1, uses, message))
      return false;
    lua_pop(state, 1);
  }
  std::optional<std::int64_t> attempt_timeout_ms;
  std::optional<std::int64_t> timeout_ms;
  if (!integer_option(state, options, "attempt_timeout_ms", min_timeout_ms, max_call_ms, attempt_timeout_ms, message) ||
      !integer_option(state, options, "timeout_ms", min_timeout_ms, max_call_ms, timeout_ms, message))
    return false;

  std::optional<std::int64_t>        max_attempts;
  std::optional<std::int64_t>        initial_ms;
  std::optional<std::int64_t>        max_ms;
  std::variant<std::int64_t, double> backoff{std::int64_t{2}};
  bool                               jitter{true};
  std::vector<std::string>           non_retryable;
  const auto                         retry_type = lua_getfield(state, options, "retry");
  if (retry_type != LUA_TNIL) {
    if (retry_type != LUA_TTABLE) {
      message = "retry must be a table";
      return false;
    }
    const auto retry = lua_absindex(state, -1);
    if (auto unknown = unknown_keys(state, retry, {"max_attempts", "initial_ms", "backoff", "max_ms", "jitter", "non_retryable"});
        !unknown.empty()) {
      message = std::format("unknown retry option {}", unknown.front());
      return false;
    }
    if (!integer_option(state, retry, "max_attempts", 1, max_call_attempts, max_attempts, message) ||
        !integer_option(state, retry, "initial_ms", 0, max_call_ms, initial_ms, message) ||
        !integer_option(state, retry, "max_ms", 0, max_call_ms, max_ms, message))
      return false;
    if (const auto type = lua_getfield(state, retry, "backoff"); type != LUA_TNIL) {
      const auto number = lua_tonumber(state, -1);
      if (type != LUA_TNUMBER || !(number >= 1.0 && number <= 10.0)) {
        message = "backoff must be a number from 1 to 10";
        return false;
      }
      if (lua_isinteger(state, -1))
        backoff = static_cast<std::int64_t>(lua_tointeger(state, -1));
      else
        backoff = number;
    }
    lua_pop(state, 1);
    if (const auto type = lua_getfield(state, retry, "jitter"); type != LUA_TNIL) {
      if (type != LUA_TBOOLEAN) {
        message = "jitter must be a boolean";
        return false;
      }
      jitter = lua_toboolean(state, -1) != 0;
    }
    lua_pop(state, 1);
    if (const auto type = lua_getfield(state, retry, "non_retryable"); type != LUA_TNIL) {
      if (type != LUA_TTABLE) {
        message = "non_retryable must be a list of error codes";
        return false;
      }
      const auto list   = lua_absindex(state, -1);
      const auto length = luaL_len(state, list);
      if (length < 0 || static_cast<std::size_t>(length) > max_non_retryable) {
        message = std::format("non_retryable holds at most {} codes", max_non_retryable);
        return false;
      }
      for (lua_Integer i = 1; i <= length; ++i) {
        std::size_t size{};
        const auto  item_type = lua_geti(state, list, i);
        const auto* code      = item_type == LUA_TSTRING ? lua_tolstring(state, -1, &size) : nullptr;
        if (code == nullptr || size == 0U || size > max_code_bytes) {
          message = std::format("non_retryable codes must be strings of 1 to {} bytes", max_code_bytes);
          return false;
        }
        non_retryable.emplace_back(code, size);
        lua_pop(state, 1);
      }
      std::ranges::sort(non_retryable);
      non_retryable.erase(std::ranges::unique(non_retryable).begin(), non_retryable.end());
    }
    lua_pop(state, 1);
  }
  lua_pop(state, 1);
  const auto initial = initial_ms.value_or(1'000);
  const auto cap     = max_ms.value_or(std::max<std::int64_t>(60'000, initial));
  if (cap < initial) {
    message = "max_ms must not be less than initial_ms";
    return false;
  }

  centurion::engine::json::writer out;
  out.begin_object();
  if (attempt_timeout_ms)
    out.key("attempt_timeout_ms").value(*attempt_timeout_ms);
  else
    out.key("attempt_timeout_ms").null();
  std::visit([&out](auto value) { out.key("backoff").value(value); }, backoff);
  out.key("initial_ms").value(initial);
  out.key("jitter").value(jitter);
  out.key("max_attempts").value(max_attempts.value_or(1));
  out.key("max_ms").value(cap);
  out.key("non_retryable").begin_array();
  for (auto const& code : non_retryable)
    out.value(code);
  out.end_array();
  out.key("schema_version").value(std::int64_t{2});
  if (timeout_ms)
    out.key("timeout_ms").value(*timeout_ms);
  else
    out.key("timeout_ms").null();
  // Only when it names a pool, so a call that names none is recorded as it was before.
  if (!uses.empty()) {
    out.key("uses").begin_object();
    for (auto const& [pool, slots] : uses)
      out.key(pool).value(slots);
    out.end_object();
  }
  out.end_object();
  auto written = out.finish();
  if (!written) {
    message = "the options cannot be written";
    return false;
  }
  policy = std::move(*written);
  return true;
}

// The failure `workflow.try_slot` returns, with its `kind`, or none for one that must fail the run. A slot's
// handler names the kind of every failure of its code. The engine's own time and size limits and a park that timed
// out carry none. Anything else, such as a copy that may not run, is not the code's failure.
auto slot_failure_value(std::string_view error_json) -> std::optional<std::string> {
  auto parsed = centurion::engine::json::document::parse(error_json);
  if (!parsed) {
    return std::nullopt;
  }
  auto const root = parsed->root();
  if (root.at_key("kind").has_value()) {
    return std::string{error_json};
  }
  auto const text = [&root](std::string_view key) {
    auto const field = root.at_key(key);
    return field ? std::string{field->get<std::string_view>().value_or("")} : std::string{};
  };
  auto const code = text("code");
  // A park's timeout ends as an unclear call under `fail` does, which the handler names `error`.
  auto const unclear = code == "effect_outcome_unknown";
  if (!unclear && code != "attempt_timed_out" && code != "activity_timed_out" && code != "result_exceeds_reservation") {
    return std::nullopt;
  }
  centurion::engine::json::writer out;
  out.begin_object();
  out.key("code").value(std::string_view{code});
  auto const message = text("message");
  out.key("message").value(std::string_view{message});
  out.key("retryable").value(false);
  out.key("kind").value(unclear ? "error" : "limit");
  out.end_object();
  auto written = out.finish();
  return written ? std::optional<std::string>{std::move(*written)} : std::nullopt;
}

// Whether a recorded activity error is one of the engine's limits (budget refusals name their
// `ceiling`), which `workflow.try_activity` never returns as a value.
auto engine_limit(std::string_view error_json) -> bool {
  auto parsed = centurion::engine::json::document::parse(error_json);
  return parsed && parsed->root().at_key("ceiling").has_value();
}

// Whether a bundle's own step failed by the host refusing to run it, which no `try_` call returns as a value. Ask it of
// such a step only: another activity's error is its own and may carry `fatal` for anything. The step's code can't write
// it, since a failure raised in Lua keeps its code, message and `retryable` alone.
auto host_refusal(std::string_view error_json) -> bool {
  auto parsed = centurion::engine::json::document::parse(error_json);
  if (!parsed) {
    return false;
  }
  auto const fatal = parsed->root().at_key("fatal");
  return fatal && fatal->get<bool>().value_or(false);
}

// Which of the three calls schedules an activity.
enum class scheduling : std::uint8_t { activity, try_activity, slot, try_slot };

// The activity type of a call of a slot. The run's copy of the code is found by the slot's name in its input.
constexpr std::string_view slot_activity_type = "slot@1";

// The activity type of a call of a bundle's own Lua activity. No contract's name lacks a namespace.
constexpr std::string_view bundle_activity_type = "bundle_step@1";

auto schedule_activity(lua_State* state, scheduling kind) -> int {
  const auto  as_value = kind == scheduling::try_activity || kind == scheduling::try_slot;
  const auto  is_slot  = kind == scheduling::slot || kind == scheduling::try_slot;
  const auto* name     = kind == scheduling::try_slot ? "workflow.try_slot"
                         : is_slot                    ? "workflow.slot"
                         : as_value                   ? "workflow.try_activity"
                                                      : "workflow.activity";
  sandbox::refuse_while_unwinding(state, name);
  auto& evaluation = *static_cast<evaluation_state*>(lua_touserdata(state, lua_upvalueindex(1)));
  if (evaluation.result_json_) {
    return luaL_error(state, "%s cannot be called after workflow.complete", name);
  }
  std::size_t command_key_length{};
  std::size_t activity_type_length{};
  std::size_t input_length{};
  const auto* command_key   = luaL_checklstring(state, 1, &command_key_length);
  const auto* activity_type = luaL_checklstring(state, 2, &activity_type_length);
  const auto* input         = luaL_checklstring(state, 3, &input_length);
  if (command_key_length == 0U || activity_type_length == 0U) {
    return luaL_error(state, "%s requires non-empty command key and activity type", name);
  }
  std::string input_json(input, input_length);
  const auto  parsed_input = centurion::engine::json::document::parse(input_json);
  if (!parsed_input) {
    return luaL_error(state, "%s input must be valid JSON", name);
  }
  if (is_slot) {
    const auto slot = std::string_view(activity_type, activity_type_length);
    if (!std::ranges::contains(evaluation.slots_, slot)) {
      centurion::engine::json::writer err_out;
      err_out.begin_object();
      err_out.key("code").value("slot_unavailable");
      err_out.key("message").value(
          std::format("{}: the run has no code for slot {}, or its manifest doesn't name it", name, slot));
      err_out.key("retryable").value(false);
      err_out.end_object();
      evaluation.error_json_ = err_out.finish().value_or(std::string{});
      return stop_evaluation(state, invalid_argument_sentinel);
    }
    centurion::engine::json::writer call;
    call.begin_object().key("slot").value(slot).key("input").value(parsed_input->root()).end_object();
    auto written = call.finish();
    if (!written) {
      return luaL_error(state, "%s input cannot be written", name);
    }
    input_json = std::move(*written);
  }
  // A name the run's own bundle gives a file of its is that file, whatever a host registered.
  const auto own    = std::string_view(activity_type, activity_type_length);
  const auto is_own = !is_slot && std::ranges::contains(evaluation.bundle_activities_, own);
  if (is_own) {
    centurion::engine::json::writer call;
    call.begin_object().key("step").value(own).key("input").value(parsed_input->root()).end_object();
    auto written = call.finish();
    if (!written) {
      return luaL_error(state, "%s input cannot be written", name);
    }
    input_json = std::move(*written);
  }
  // Code of the run's own, a slot's or the bundle's, is no contract of the host's.
  const auto  is_code = is_slot || is_own;
  std::string retry_policy_json{R"json({"max_attempts":1})json"};
  if (evaluation.call_options_ && !lua_isnoneornil(state, 4)) {
    std::string message;
    if (!call_policy(state, 4, evaluation.pool_uses_, retry_policy_json, message)) {
      centurion::engine::json::writer err_out;
      err_out.begin_object();
      err_out.key("code").value("invalid_argument");
      err_out.key("message").value(std::format("{}: {}", name, message));
      err_out.key("retryable").value(false);
      err_out.end_object();
      evaluation.error_json_ = err_out.finish().value_or(std::string{});
      return stop_evaluation(state, invalid_argument_sentinel);
    }
  }
  workflow::activity_command command{
      .command_key_   = std::string(command_key, command_key_length),
      .activity_type_ = is_slot  ? std::string{slot_activity_type}
                        : is_own ? std::string{bundle_activity_type}
                                 : std::string(activity_type, activity_type_length),
      // Such code is a Lua activity: its attempts repeat safely, each call following its own rule.
      .effect_                     = is_code ? store::activity_effect::idempotent : store::activity_effect::pure,
      .idempotency_key_            = std::nullopt,
      .reconciliation_policy_json_ = "{}",
      .late_result_policy_json_    = "{}",
      .input_json_                 = input_json,
      .input_sha256_               = crypto::sha256_hex(input_json),
      .retry_policy_json_          = std::move(retry_policy_json),
      .timeout_at_                 = std::nullopt,
  };
  if (!evaluation.command_keys_.insert(command.command_key_).second) {
    evaluation.command_order_.push_back({.kind_ = workflow::command_kind::activity, .command_key_ = command.command_key_});
    evaluation.error_json_ =
        R"json({"code":"invalid_command_history","message":"Durable command key was emitted more than once","retryable":false})json";
    return stop_evaluation(state, invalid_history_sentinel);
  }
  const auto ordinal = evaluation.activity_ordinal_++;
  if (ordinal >= evaluation.activities_.size()) {
    // A genuinely new scheduling decision: resolve effect and contract from the live registry. Neither the
    // workflow source nor caller input ever supplies these fields, so a script cannot downgrade an unsafe
    // contract to `pure` or invent a contract row for an unauthorized extension.
    // A step's input goes into the call's one level down, where one nested to the limit no longer reads.
    if (is_own && !centurion::engine::json::document::parse(command.input_json_)) {
      centurion::engine::json::writer err_out;
      err_out.begin_object();
      err_out.key("code").value("invalid_argument");
      err_out.key("message").value(std::format("{}: the input is nested too deep for a step of the bundle's own", name));
      err_out.key("retryable").value(false);
      err_out.end_object();
      evaluation.error_json_ = err_out.finish().value_or(std::string{});
      return stop_evaluation(state, invalid_argument_sentinel);
    }
    if (evaluation.contract_resolver_ && !is_code) {
      auto lookup = (*evaluation.contract_resolver_)(command.activity_type_);
      if (!lookup.registered_) {
        evaluation.error_json_ =
            R"json({"code":"unknown_contract","message":"No extension is registered for this contract","retryable":false})json";
        return stop_evaluation(state, contract_refused_sentinel);
      }
      if (!lookup.authorized_ || !lookup.contract_id_) {
        evaluation.error_json_ =
            R"json({"code":"unauthorized_contract","message":"Extension is registered but not authorized to invoke","retryable":false})json";
        return stop_evaluation(state, contract_refused_sentinel);
      }
      command.effect_      = lookup.effect_;
      command.contract_id_ = lookup.contract_id_;
    }
    evaluation.activity_ = std::move(command);
    return stop_evaluation(state, activity_boundary_sentinel);
  }

  const auto& recorded = evaluation.activities_[ordinal];
  if (evaluation.contract_resolver_ && !is_code) {
    // Replay trusts the recorded row rather than re-resolving: an extension uninstalled or redefined since
    // this run was first scheduled must never change what that already-committed decision meant.
    command.effect_      = recorded.effect_;
    command.contract_id_ = recorded.contract_id_;
  }
  evaluation.command_order_.push_back({.kind_ = workflow::command_kind::activity, .command_key_ = command.command_key_});
  evaluation.replayed_commands_.push_back(std::move(command));
  if (recorded.status_ == store::activity_status::completed && recorded.result_json_) {
    lua_pushlstring(state, recorded.result_json_->data(), recorded.result_json_->size());
    return 1;
  }
  // `try_activity` and `try_slot` return a failed step as `nil, error`, unless the failure is one of the engine's
  // limits or, for a slot, not a failure of its code.
  if (as_value && recorded.status_ == store::activity_status::failed && recorded.error_json_ &&
      !engine_limit(*recorded.error_json_) && !(is_own && host_refusal(*recorded.error_json_))) {
    if (auto value = is_slot ? slot_failure_value(*recorded.error_json_) : recorded.error_json_) {
      lua_pushnil(state);
      lua_pushlstring(state, value->data(), value->size());
      return 2;
    }
  }
  if (recorded.status_ == store::activity_status::failed || recorded.status_ == store::activity_status::cancelled ||
      recorded.status_ == store::activity_status::abandoned) {
    evaluation.error_json_ = recorded.error_json_.value_or(
        R"json({"code":"activity_failed","message":"Durable activity did not complete","retryable":false})json");
    return stop_evaluation(state, activity_failure_sentinel);
  }
  evaluation.error_json_ =
      R"json({"code":"invalid_activity_history","message":"Workflow resumed before its activity was terminal","retryable":false})json";
  return stop_evaluation(state, invalid_history_sentinel);
}

auto run_activity(lua_State* state) -> int {
  return schedule_activity(state, scheduling::activity);
}

auto try_activity(lua_State* state) -> int {
  return schedule_activity(state, scheduling::try_activity);
}

auto run_slot(lua_State* state) -> int {
  return schedule_activity(state, scheduling::slot);
}

auto try_slot(lua_State* state) -> int {
  return schedule_activity(state, scheduling::try_slot);
}

// `workflow.has_slot(name)`: whether the run can call the slot. Fixed at the run's start, so a replay answers as
// the first evaluation did.
auto has_slot(lua_State* state) -> int {
  auto&       evaluation = *static_cast<evaluation_state*>(lua_touserdata(state, lua_upvalueindex(1)));
  std::size_t length{};
  const auto* raw  = luaL_checklstring(state, 1, &length);
  auto const  slot = std::string_view(raw, length);
  lua_pushboolean(state, std::ranges::contains(evaluation.slots_, slot) ? 1 : 0);
  return 1;
}

// `workflow.fail(error_json)`: ends the run `failed` with a structured error, at once. A boundary, so
// `pcall` can't catch it and nothing after it runs.
auto fail_workflow(lua_State* state) -> int {
  sandbox::refuse_while_unwinding(state, "workflow.fail");
  auto& evaluation = *static_cast<evaluation_state*>(lua_touserdata(state, lua_upvalueindex(1)));
  if (evaluation.result_json_) {
    return luaL_error(state, "workflow.fail cannot be called after workflow.complete");
  }
  std::size_t length{};
  const auto* error  = luaL_checklstring(state, 1, &length);
  auto        parsed = centurion::engine::json::document::parse(std::string_view(error, length));
  const auto  valid  = [&parsed] {
    if (!parsed || !parsed->root().get_object())
      return false;
    auto code = parsed->root().at_key("code");
    if (!code)
      return false;
    auto text = code->get<std::string_view>();
    return text.has_value() && !text->empty();
  }();
  if (!valid) {
    return luaL_error(state, "workflow.fail requires a JSON object with a non-empty string code");
  }
  evaluation.error_json_.emplace(error, length);
  return stop_evaluation(state, workflow_failed_sentinel);
}

/**
 * @brief Shared body of `workflow.hold` and `workflow.release`.
 *
 * Neither function touches a live registry, and that is the design rather than an omission. The
 * evaluator destroys its `lua_State` at every suspension and re-executes the whole script on each
 * evaluation, while `host::liveness_registry` counts rather than deduplicates -- so a host function
 * that acquired directly would take a fresh hold on every replay and the host would never retire,
 * which is the exact inverse of what a hold is for. What the call does instead is *record a
 * decision*: the first evaluation to reach this ordinal emits it as new, and every later evaluation
 * finds it already in the journal and reconstructs it, consulting nothing live.
 *
 * The label is the only thing the script supplies. The run id half of the registry key comes from
 * the run, never from Lua, so a script cannot attribute its hold to another run.
 */
auto record_liveness_decision(lua_State* state, bool acquire) -> int {
  const auto* verb = acquire ? "workflow.hold" : "workflow.release";
  sandbox::refuse_while_unwinding(state, verb);
  auto& evaluation = *static_cast<evaluation_state*>(lua_touserdata(state, lua_upvalueindex(1)));
  if (evaluation.result_json_) {
    return luaL_error(state, "%s cannot be called after workflow.complete", verb);
  }
  std::size_t label_length{};
  const auto* label_text = luaL_checklstring(state, 1, &label_length);
  const auto  label      = std::string_view(label_text, label_length);
  // Refused at acquisition with a specific diagnostic, never truncated and never escaped later. The
  // label reaches the registry name, the durable journal, the status report and any log line that
  // renders one; bounding it here is what lets every one of those treat it as already safe.
  if (label.empty()) {
    return luaL_error(state, "%s requires a non-empty label", verb);
  }
  if (label.size() > workflow::max_liveness_label_bytes) {
    return luaL_error(state, "%s label is %d bytes; the limit is %d", verb, static_cast<int>(label.size()),
                      static_cast<int>(workflow::max_liveness_label_bytes));
  }
  for (std::size_t offset = 0; offset < label.size(); ++offset) {
    if (!workflow::is_permitted_liveness_byte(label[offset])) {
      // Rendered as hex rather than echoed: a diagnostic quoting the input would reintroduce, one
      // layer out, exactly the injection this refusal exists to stop.
      return luaL_error(state, "%s label has a forbidden byte 0x%02x at offset %d; permitted bytes are A-Z a-z 0-9 . : _ -", verb,
                        static_cast<unsigned>(static_cast<unsigned char>(label[offset])), static_cast<int>(offset));
    }
  }
  auto       decision = workflow::liveness_decision{.label_ = std::string(label), .acquire_ = acquire};
  const auto ordinal  = evaluation.liveness_ordinal_++;
  if (ordinal >= evaluation.liveness_journal_.size()) {
    evaluation.liveness_decisions_.push_back(std::move(decision));
    return 0;
  }
  // Reconstructed, not re-resolved. What the script said is recorded as-is and handed back to the
  // worker, which compares it against the committed journal; a divergence fails the run as
  // nondeterministic rather than being silently reconciled here.
  evaluation.replayed_liveness_.push_back(std::move(decision));
  return 0;
}

auto hold_liveness(lua_State* state) -> int {
  return record_liveness_decision(state, true);
}

auto release_liveness(lua_State* state) -> int {
  return record_liveness_decision(state, false);
}

// ---- child workflows ------------------------------------------------------------------------------------------

constexpr std::size_t   maximum_child_items       = 10'000;
constexpr std::size_t   maximum_reported_failures = 100;
constexpr std::uint32_t default_child_concurrency = 8;

auto valid_child_item_key(std::string_view key) noexcept -> bool {
  return !key.empty() && key.size() <= 128U && std::ranges::all_of(key, workflow::is_permitted_liveness_byte);
}

auto valid_workflow_ref(std::string_view ref) noexcept -> bool {
  return !ref.empty() && ref.size() <= 256U;
}

auto evaluation_of(lua_State* state) -> evaluation_state& {
  return *static_cast<evaluation_state*>(lua_touserdata(state, lua_upvalueindex(1)));
}

auto group_digest(const workflow::child_group_command& command) -> std::string {
  std::vector<store::child_item_request> items;
  items.reserve(command.items_.size());
  for (auto const& item : command.items_) {
    items.push_back(store::child_item_request{.item_key_      = item.item_key_,
                                              .workflow_ref_  = item.workflow_ref_,
                                              .definition_id_ = std::nullopt,
                                              .input_json_    = item.input_json_,
                                              .refusal_json_  = std::nullopt,
                                              .grant_names_   = item.grant_names_});
  }
  return store::child_group_digest(items);
}

auto invalid_history(lua_State* state, evaluation_state& evaluation, std::string_view error_json) -> int {
  evaluation.error_json_ = std::string(error_json);
  return stop_evaluation(state, invalid_history_sentinel);
}

// Issues a group command. A new group stops the evaluation; a recorded one is consumed, and returned once resolved.
auto issue_group(lua_State* state, evaluation_state& evaluation, workflow::child_group_command command)
    -> const workflow::recorded_child_group* {
  command.group_digest_ = group_digest(command);
  if (!evaluation.command_keys_.insert(command.command_key_).second) {
    evaluation.command_order_.push_back({.kind_ = workflow::command_kind::children, .command_key_ = command.command_key_});
    invalid_history(
        state, evaluation,
        R"json({"code":"invalid_command_history","message":"Durable command key was emitted more than once","retryable":false})json");
    return nullptr;
  }
  const auto ordinal = evaluation.group_ordinal_++;
  if (ordinal >= evaluation.child_groups_.size()) {
    evaluation.children_ = std::move(command);
    stop_evaluation(state, children_boundary_sentinel);
    return nullptr;
  }
  auto const& recorded = evaluation.child_groups_[ordinal];
  evaluation.command_order_.push_back({.kind_ = workflow::command_kind::children, .command_key_ = command.command_key_});
  command.items_.clear();
  evaluation.replayed_children_.push_back(std::move(command));
  if (recorded.group_.open_) {
    invalid_history(
        state, evaluation,
        R"json({"code":"invalid_child_history","message":"Workflow resumed before its child group resolved","retryable":false})json");
    return nullptr;
  }
  return std::addressof(recorded);
}

auto checked_input(lua_State* state, int index, std::string_view function) -> std::string {
  std::size_t length{};
  const auto* text = luaL_checklstring(state, index, &length);
  std::string input(text, length);
  if (!centurion::engine::json::document::parse(input))
    luaL_error(state, "%s input must be valid JSON", std::string(function).c_str());
  return input;
}

auto field_string(lua_State* state, int table, const char* name) -> std::optional<std::string> {
  const auto                 type = lua_getfield(state, table, name);
  std::optional<std::string> value;
  if (type == LUA_TSTRING) {
    std::size_t length{};
    const auto* text = lua_tolstring(state, -1, &length);
    value            = std::string(text, length);
  } else if (type != LUA_TNIL) {
    lua_pop(state, 1);
    luaL_error(state, "workflow.children field %s must be a string", name);
  }
  lua_pop(state, 1);
  return value;
}

// The most capability names a child may list.
constexpr std::size_t maximum_grant_names = 256U;

// `grants` at @p index, on `lua-5.5-v11`: nil, or an array of capability names, returned sorted and
// without repeats.
auto grant_names(lua_State* state, int index, const char* function) -> std::optional<std::vector<std::string>> {
  if (lua_isnil(state, index))
    return std::nullopt;
  if (!lua_istable(state, index))
    luaL_error(state, "%s grants must be an array of capability names", function);
  const auto count = luaL_len(state, index);
  if (count < 0 || static_cast<std::size_t>(count) > maximum_grant_names)
    luaL_error(state, "%s takes at most 256 grants", function);
  std::vector<std::string> names;
  names.reserve(static_cast<std::size_t>(count));
  for (lua_Integer position = 1; position <= count; ++position) {
    std::size_t length{};
    const auto* name = lua_geti(state, index, position) == LUA_TSTRING ? lua_tolstring(state, -1, &length) : nullptr;
    if (!name || !capability::valid_name(std::string_view(name, length)))
      luaL_error(state, "%s grant %d must be a capability name", function, static_cast<int>(position));
    names.emplace_back(name, length);
    lua_pop(state, 1);
  }
  std::ranges::sort(names);
  names.erase(std::ranges::unique(names).begin(), names.end());
  return names;
}

// The `grants` field of the table at @p table, on `lua-5.5-v11`; nothing before it.
auto grant_names_field(lua_State* state, int table, const char* function) -> std::optional<std::vector<std::string>> {
  if (!since(evaluation_of(state).api_, host_api::durable_v11))
    return std::nullopt;
  lua_getfield(state, table, "grants");
  auto names = grant_names(state, lua_gettop(state), function);
  lua_pop(state, 1);
  return names;
}

// The fourth argument of `workflow.child` and `workflow.start` on `lua-5.5-v11`: nil, or `{grants = {...}}`.
auto start_options(lua_State* state, const char* function) -> std::optional<std::vector<std::string>> {
  if (!since(evaluation_of(state).api_, host_api::durable_v11) || lua_isnoneornil(state, 4))
    return std::nullopt;
  if (!lua_istable(state, 4))
    luaL_error(state, "%s options must be a table", function);
  lua_pushnil(state);
  while (lua_next(state, 4) != 0) {
    if (lua_type(state, -2) != LUA_TSTRING || std::string_view(lua_tostring(state, -2)) != "grants")
      luaL_error(state, "%s takes only the option grants", function);
    lua_pop(state, 1);
  }
  return grant_names_field(state, 4, function);
}

// workflow.children(key, spec) -> outcome table
auto run_children(lua_State* state) -> int {
  sandbox::refuse_while_unwinding(state, "workflow.children");
  auto& evaluation = evaluation_of(state);
  if (evaluation.result_json_)
    return luaL_error(state, "workflow.children cannot be called after workflow.complete");
  std::size_t key_length{};
  const auto* key = luaL_checklstring(state, 1, &key_length);
  luaL_checktype(state, 2, LUA_TTABLE);
  if (key_length == 0U)
    return luaL_error(state, "workflow.children requires a non-empty command key");

  workflow::child_group_command command{.command_key_  = std::string(key, key_length),
                                        .on_failure_   = store::child_failure_mode::collect_all,
                                        .concurrency_  = default_child_concurrency,
                                        .group_digest_ = {},
                                        .items_        = {}};
  const auto                    default_workflow = field_string(state, 2, "workflow");
  const auto                    default_grants   = grant_names_field(state, 2, "workflow.children");
  const auto                    on_failure       = field_string(state, 2, "on_failure");
  if (on_failure == std::optional<std::string>{"fail_fast"})
    command.on_failure_ = store::child_failure_mode::fail_fast;
  else if (on_failure != std::optional<std::string>{"collect_all"})
    return luaL_error(state, "workflow.children requires on_failure = \"collect_all\" or \"fail_fast\"");
  if (lua_getfield(state, 2, "concurrency") != LUA_TNIL) {
    int  integral{};
    auto value = lua_tointegerx(state, -1, &integral);
    if (!integral || value < 1 || value > 256)
      return luaL_error(state, "workflow.children concurrency must be an integer from 1 to 256");
    command.concurrency_ = static_cast<std::uint32_t>(value);
  }
  lua_pop(state, 1);

  if (lua_getfield(state, 2, "items") != LUA_TTABLE)
    return luaL_error(state, "workflow.children requires an items array");
  const auto count = luaL_len(state, -1);
  if (count < 1 || static_cast<std::size_t>(count) > maximum_child_items)
    return luaL_error(state, "workflow.children takes 1 to 10000 items");
  std::set<std::string> keys;
  command.items_.reserve(static_cast<std::size_t>(count));
  for (lua_Integer index = 1; index <= count; ++index) {
    if (lua_geti(state, -1, index) != LUA_TTABLE)
      return luaL_error(state, "workflow.children item %d must be a table", static_cast<int>(index));
    const auto item     = lua_gettop(state);
    auto       item_key = field_string(state, item, "key");
    auto       input    = field_string(state, item, "input");
    auto       target   = field_string(state, item, "workflow");
    auto       grants   = grant_names_field(state, item, "workflow.children");
    if (!target)
      target = default_workflow;
    if (!grants)
      grants = default_grants;
    if (!item_key || !valid_child_item_key(*item_key))
      return luaL_error(state, "workflow.children item %d needs a key of 1 to 128 letters, digits, '.', ':', '_' or '-'",
                        static_cast<int>(index));
    if (!keys.insert(*item_key).second)
      return luaL_error(state, "workflow.children item key %s appears twice", item_key->c_str());
    if (!target || !valid_workflow_ref(*target))
      return luaL_error(state, "workflow.children item %s names no workflow", item_key->c_str());
    if (!input || !centurion::engine::json::document::parse(*input))
      return luaL_error(state, "workflow.children item %s input must be valid JSON", item_key->c_str());
    command.items_.push_back(workflow::child_item_command{.item_key_     = std::move(*item_key),
                                                          .workflow_ref_ = std::move(*target),
                                                          .input_json_   = std::move(*input),
                                                          .grant_names_  = std::move(grants)});
    lua_pop(state, 1);
  }
  lua_pop(state, 1);

  const auto* recorded = issue_group(state, evaluation, std::move(command));
  if (!recorded)
    return 0;

  // The outcome: counts over the items settled through `settled_through`, and the failures in item order.
  std::size_t succeeded = 0, failed = 0, cancelled = 0;
  for (auto const& item : recorded->settled_) {
    if (item.terminal_status_ == "completed")
      ++succeeded;
    else if (item.terminal_status_ == "cancelled")
      ++cancelled;
    else
      ++failed;
  }
  const auto total = static_cast<std::size_t>(recorded->group_.item_count_);
  lua_createtable(state, 0, 8);
  lua_pushinteger(state, static_cast<lua_Integer>(total));
  lua_setfield(state, -2, "total");
  lua_pushinteger(state, static_cast<lua_Integer>(succeeded));
  lua_setfield(state, -2, "succeeded");
  lua_pushinteger(state, static_cast<lua_Integer>(failed));
  lua_setfield(state, -2, "failed");
  lua_pushinteger(state, static_cast<lua_Integer>(cancelled));
  lua_setfield(state, -2, "cancelled");
  lua_pushinteger(state, static_cast<lua_Integer>(total - recorded->settled_.size()));
  lua_setfield(state, -2, "skipped");
  lua_createtable(state, static_cast<int>(std::min(failed + cancelled, maximum_reported_failures)), 0);
  lua_Integer reported  = 0;
  bool        truncated = false;
  for (auto const& item : recorded->settled_) {
    if (item.terminal_status_ == "completed")
      continue;
    if (static_cast<std::size_t>(reported) == maximum_reported_failures) {
      truncated = true;
      break;
    }
    lua_createtable(state, 0, 3);
    lua_pushlstring(state, item.item_key_.data(), item.item_key_.size());
    lua_setfield(state, -2, "key");
    lua_pushlstring(state, item.terminal_status_.data(), item.terminal_status_.size());
    lua_setfield(state, -2, "status");
    if (item.body_json_) {
      lua_pushlstring(state, item.body_json_->data(), item.body_json_->size());
      lua_setfield(state, -2, "error");
    }
    lua_seti(state, -2, ++reported);
  }
  lua_setfield(state, -2, "failures");
  lua_pushboolean(state, truncated ? 1 : 0);
  lua_setfield(state, -2, "failures_truncated");
  if (recorded->group_.triggered_by_) {
    lua_pushlstring(state, recorded->group_.triggered_by_->data(), recorded->group_.triggered_by_->size());
    lua_setfield(state, -2, "triggered_by");
  }
  return 1;
}

// workflow.child(key, workflow, input) -> result JSON; a child that doesn't complete fails the parent.
auto run_child(lua_State* state) -> int {
  sandbox::refuse_while_unwinding(state, "workflow.child");
  auto& evaluation = evaluation_of(state);
  if (evaluation.result_json_)
    return luaL_error(state, "workflow.child cannot be called after workflow.complete");
  std::size_t key_length{};
  std::size_t ref_length{};
  const auto* key = luaL_checklstring(state, 1, &key_length);
  const auto* ref = luaL_checklstring(state, 2, &ref_length);
  if (key_length == 0U || !valid_workflow_ref(std::string_view(ref, ref_length)))
    return luaL_error(state, "workflow.child requires a non-empty command key and workflow");
  auto input  = checked_input(state, 3, "workflow.child");
  auto grants = start_options(state, "workflow.child");

  workflow::child_group_command command{
      .command_key_  = std::string(key, key_length),
      .on_failure_   = store::child_failure_mode::fail_fast,
      .concurrency_  = 1,
      .group_digest_ = {},
      .items_        = {workflow::child_item_command{.item_key_     = "child",
                                                     .workflow_ref_ = std::string(ref, ref_length),
                                                     .input_json_   = std::move(input),
                                                     .grant_names_  = std::move(grants)}},
  };
  const auto* recorded = issue_group(state, evaluation, std::move(command));
  if (!recorded)
    return 0;
  const auto* settled = recorded->settled_.empty() ? nullptr : std::addressof(recorded->settled_.front());
  if (settled && settled->terminal_status_ == "completed" && settled->body_json_) {
    lua_pushlstring(state, settled->body_json_->data(), settled->body_json_->size());
    return 1;
  }
  centurion::engine::json::writer out;
  out.begin_object();
  out.key("code").value("child_failed");
  out.key("message").value("Child workflow did not complete");
  out.key("retryable").value(false);
  out.key("child").begin_object();
  if (settled && settled->child_run_id_)
    out.key("run_id").value(*settled->child_run_id_);
  out.key("status").value(settled ? std::string_view(settled->terminal_status_) : std::string_view("unsettled"));
  if (settled && settled->body_json_) {
    if (auto body = centurion::engine::json::document::parse(*settled->body_json_))
      out.key("error").value(body->root());
  }
  out.end_object();
  out.end_object();
  evaluation.error_json_ = out.finish().value_or(
      std::string{R"json({"code":"child_failed","message":"Child workflow did not complete","retryable":false})json"});
  return stop_evaluation(state, child_failure_sentinel);
}

// workflow.child_result(key, item_key) -> status, result or error JSON
auto child_result(lua_State* state) -> int {
  sandbox::refuse_while_unwinding(state, "workflow.child_result");
  auto&       evaluation = evaluation_of(state);
  std::size_t key_length{};
  std::size_t item_length{};
  const auto* key         = luaL_checklstring(state, 1, &key_length);
  const auto* item        = luaL_checklstring(state, 2, &item_length);
  const auto  command_key = std::string_view(key, key_length);
  const auto  found       = std::ranges::find(
      evaluation.child_groups_, command_key,
      [](const workflow::recorded_child_group& group) -> std::string_view { return group.group_.command_key_; });
  if (found == evaluation.child_groups_.end())
    return luaL_error(state, "workflow.child_result: no child group was recorded under %s", key);
  const auto group    = static_cast<std::size_t>(std::ranges::distance(evaluation.child_groups_.begin(), found));
  auto [index, built] = evaluation.settled_index_.try_emplace(group);
  if (built) {
    for (std::size_t position = 0; position < found->settled_.size(); ++position)
      index->second.emplace(found->settled_[position].item_key_, position);
  }
  const auto entry = index->second.find(std::string_view(item, item_length));
  if (entry == index->second.end()) {
    lua_pushliteral(state, "unsettled");
    return 1;
  }
  auto const& settled = found->settled_[entry->second];
  lua_pushlstring(state, settled.terminal_status_.data(), settled.terminal_status_.size());
  if (settled.body_json_)
    lua_pushlstring(state, settled.body_json_->data(), settled.body_json_->size());
  else
    lua_pushnil(state);
  return 2;
}

// The longest `workflow.sleep`: 30 days.
constexpr std::int64_t maximum_sleep_ms = 2'592'000'000;

// workflow.sleep(key, ms) and workflow.sleep_until(key, epoch_ms) -> the recorded fire time, in epoch milliseconds
auto run_timer(lua_State* state, store::timer_kind kind, const char* name) -> int {
  sandbox::refuse_while_unwinding(state, name);
  auto& evaluation = evaluation_of(state);
  if (evaluation.result_json_)
    return luaL_error(state, "%s cannot be called after workflow.complete", name);
  std::size_t key_length{};
  const auto* key = luaL_checklstring(state, 1, &key_length);
  int         exact{};
  const auto  requested = lua_tointegerx(state, 2, &exact);
  const auto  high      = kind == store::timer_kind::sleep ? maximum_sleep_ms : std::numeric_limits<std::int64_t>::max();
  if (key_length == 0U || key_length > 256U || lua_type(state, 2) != LUA_TNUMBER || exact == 0 || requested < 0 ||
      requested > high) {
    centurion::engine::json::writer err_out;
    err_out.begin_object();
    err_out.key("code").value("invalid_argument");
    err_out.key("message").value(kind == store::timer_kind::sleep
                                     ? std::format("{} takes a command key of 1 to 256 bytes and 0 to {} ms", name, high)
                                     : std::format("{} takes a command key of 1 to 256 bytes and a non-negative time", name));
    err_out.key("retryable").value(false);
    err_out.end_object();
    evaluation.error_json_ = err_out.finish().value_or(std::string{});
    return stop_evaluation(state, invalid_argument_sentinel);
  }
  workflow::timer_command command{.command_key_ = std::string(key, key_length), .kind_ = kind, .requested_ms_ = requested};
  if (!evaluation.command_keys_.insert(command.command_key_).second) {
    evaluation.command_order_.push_back({.kind_ = workflow::command_kind::timer, .command_key_ = command.command_key_});
    return invalid_history(
        state, evaluation,
        R"json({"code":"invalid_command_history","message":"Durable command key was emitted more than once","retryable":false})json");
  }
  const auto ordinal = evaluation.timer_ordinal_++;
  if (ordinal >= evaluation.timers_.size()) {
    evaluation.timer_ = std::move(command);
    return stop_evaluation(state, timer_boundary_sentinel);
  }
  auto const& recorded = evaluation.timers_[ordinal];
  evaluation.command_order_.push_back({.kind_ = workflow::command_kind::timer, .command_key_ = command.command_key_});
  evaluation.replayed_timers_.push_back(std::move(command));
  if (!recorded.fired_at_) {
    // Firing commits the event and makes the run runnable together, and a resume waits while a timer is pending,
    // so an evaluation never meets an unfired timer it recorded; if one does, history is not what it should be.
    return invalid_history(
        state, evaluation,
        R"json({"code":"invalid_command_history","message":"A durable timer was replayed before it fired","retryable":false})json");
  }
  lua_pushinteger(state, *recorded.fired_at_);
  return 1;
}

auto sleep_for(lua_State* state) -> int {
  return run_timer(state, store::timer_kind::sleep, "workflow.sleep");
}

auto sleep_until(lua_State* state) -> int {
  return run_timer(state, store::timer_kind::until, "workflow.sleep_until");
}

// A signal name: 1 to 128 bytes of letters, digits, `.`, `:`, `_` and `-`.
auto valid_signal_name(std::string_view name) -> bool {
  return !name.empty() && name.size() <= 128U && std::ranges::all_of(name, [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == ':' || c == '_' ||
           c == '-';
  });
}

// workflow.receive(key, name [, {timeout_ms = ms}]) -> the received payload's JSON, or nil when it timed out
auto receive_signal(lua_State* state) -> int {
  sandbox::refuse_while_unwinding(state, "workflow.receive");
  auto& evaluation = evaluation_of(state);
  if (evaluation.result_json_)
    return luaL_error(state, "workflow.receive cannot be called after workflow.complete");
  std::size_t                 key_length{};
  const auto*                 key = luaL_checklstring(state, 1, &key_length);
  std::size_t                 name_length{};
  const auto*                 name = lua_type(state, 2) == LUA_TSTRING ? lua_tolstring(state, 2, &name_length) : nullptr;
  std::optional<std::int64_t> timeout_ms;
  std::string                 message;
  if (key_length == 0U || key_length > 256U || name == nullptr || !valid_signal_name(std::string_view(name, name_length))) {
    message = "workflow.receive takes a command key of 1 to 256 bytes and a signal name of 1 to 128 bytes of letters, "
              "digits, '.', ':', '_' and '-'";
  } else if (!lua_isnoneornil(state, 3)) {
    if (!lua_istable(state, 3)) {
      message = "workflow.receive's options must be a table";
    } else if (auto unknown = unknown_keys(state, 3, {"timeout_ms"}); !unknown.empty()) {
      message = std::format("workflow.receive has no option {}", unknown.front());
    } else {
      integer_option(state, 3, "timeout_ms", 0, maximum_sleep_ms, timeout_ms, message);
    }
  }
  if (!message.empty()) {
    centurion::engine::json::writer err_out;
    err_out.begin_object();
    err_out.key("code").value("invalid_argument");
    err_out.key("message").value(message);
    err_out.key("retryable").value(false);
    err_out.end_object();
    evaluation.error_json_ = err_out.finish().value_or(std::string{});
    return stop_evaluation(state, invalid_argument_sentinel);
  }
  workflow::signal_command command{
      .command_key_ = std::string(key, key_length), .name_ = std::string(name, name_length), .timeout_ms_ = timeout_ms};
  if (!evaluation.command_keys_.insert(command.command_key_).second) {
    evaluation.command_order_.push_back({.kind_ = workflow::command_kind::signal, .command_key_ = command.command_key_});
    return invalid_history(
        state, evaluation,
        R"json({"code":"invalid_command_history","message":"Durable command key was emitted more than once","retryable":false})json");
  }
  const auto ordinal = evaluation.signal_ordinal_++;
  if (ordinal >= evaluation.signals_.size()) {
    evaluation.signal_ = std::move(command);
    return stop_evaluation(state, signal_boundary_sentinel);
  }
  auto const& recorded = evaluation.signals_[ordinal];
  evaluation.command_order_.push_back({.kind_ = workflow::command_kind::signal, .command_key_ = command.command_key_});
  evaluation.replayed_signals_.push_back(std::move(command));
  if (!recorded.settled_) {
    // A receive settles in the transaction that makes its run runnable, and a resume waits while one is open, so
    // an evaluation never meets an open receive it recorded; if one does, history is not what it should be.
    return invalid_history(
        state, evaluation,
        R"json({"code":"invalid_command_history","message":"A signal receive was replayed before it settled","retryable":false})json");
  }
  if (recorded.payload_json_)
    lua_pushlstring(state, recorded.payload_json_->data(), recorded.payload_json_->size());
  else
    lua_pushnil(state);
  return 1;
}

// workflow.start(key, workflow, input) -> run id, or nil and the refusal JSON
auto start_detached_run(lua_State* state) -> int {
  sandbox::refuse_while_unwinding(state, "workflow.start");
  auto& evaluation = evaluation_of(state);
  if (evaluation.result_json_)
    return luaL_error(state, "workflow.start cannot be called after workflow.complete");
  std::size_t key_length{};
  std::size_t ref_length{};
  const auto* key = luaL_checklstring(state, 1, &key_length);
  const auto* ref = luaL_checklstring(state, 2, &ref_length);
  if (key_length == 0U || !valid_workflow_ref(std::string_view(ref, ref_length)))
    return luaL_error(state, "workflow.start requires a non-empty command key and workflow");
  auto                             input  = checked_input(state, 3, "workflow.start");
  auto                             grants = start_options(state, "workflow.start");
  auto                             digest = crypto::sha256_hex(input);
  workflow::detached_start_command command{.command_key_  = std::string(key, key_length),
                                           .workflow_ref_ = std::string(ref, ref_length),
                                           .input_json_   = std::move(input),
                                           .input_sha256_ = std::move(digest),
                                           .grant_names_  = std::move(grants)};
  if (!evaluation.command_keys_.insert(command.command_key_).second) {
    evaluation.command_order_.push_back({.kind_ = workflow::command_kind::detached, .command_key_ = command.command_key_});
    return invalid_history(
        state, evaluation,
        R"json({"code":"invalid_command_history","message":"Durable command key was emitted more than once","retryable":false})json");
  }
  const auto ordinal = evaluation.start_ordinal_++;
  if (ordinal >= evaluation.detached_starts_.size()) {
    evaluation.detached_start_ = std::move(command);
    return stop_evaluation(state, detached_boundary_sentinel);
  }
  auto const& recorded = evaluation.detached_starts_[ordinal];
  evaluation.command_order_.push_back({.kind_ = workflow::command_kind::detached, .command_key_ = command.command_key_});
  command.input_json_.clear();
  evaluation.replayed_starts_.push_back(std::move(command));
  if (recorded.run_id_) {
    lua_pushlstring(state, recorded.run_id_->data(), recorded.run_id_->size());
    return 1;
  }
  lua_pushnil(state);
  auto const refusal = recorded.refusal_json_.value_or("{}");
  lua_pushlstring(state, refusal.data(), refusal.size());
  return 2;
}

auto run_interaction(lua_State* state) -> int {
  sandbox::refuse_while_unwinding(state, "workflow.interact");
  auto& evaluation = *static_cast<evaluation_state*>(lua_touserdata(state, lua_upvalueindex(1)));
  if (evaluation.result_json_)
    return luaL_error(state, "workflow.interact cannot be called after workflow.complete");
  std::size_t command_key_length{};
  std::size_t input_length{};
  const auto* command_key = luaL_checklstring(state, 1, &command_key_length);
  const auto* input       = luaL_checklstring(state, 2, &input_length);
  auto        command =
      parse_interaction_command(std::string_view(command_key, command_key_length), std::string_view(input, input_length));
  if (!command)
    return luaL_error(state, "%s", command.error().c_str());
  if (!evaluation.command_keys_.insert(command->command_key_).second) {
    evaluation.command_order_.push_back({.kind_ = workflow::command_kind::interaction, .command_key_ = command->command_key_});
    evaluation.error_json_ =
        R"json({"code":"invalid_command_history","message":"Durable command key was emitted more than once","retryable":false})json";
    return stop_evaluation(state, invalid_history_sentinel);
  }
  const auto ordinal = evaluation.interaction_ordinal_++;
  if (ordinal >= evaluation.interactions_.size()) {
    evaluation.interaction_ = std::move(*command);
    return stop_evaluation(state, interaction_boundary_sentinel);
  }
  const auto& recorded = evaluation.interactions_[ordinal];
  evaluation.command_order_.push_back({.kind_ = workflow::command_kind::interaction, .command_key_ = command->command_key_});
  evaluation.replayed_interactions_.push_back(std::move(*command));
  if (recorded.status_ == store::interaction_status::pending)
    return stop_evaluation(state, interaction_pending_sentinel);
  if (recorded.status_ == store::interaction_status::answered && recorded.response_json_) {
    lua_pushlstring(state, recorded.response_json_->data(), recorded.response_json_->size());
    return 1;
  }
  const auto code = recorded.status_ == store::interaction_status::expired ? "interaction_expired" : "interaction_cancelled";
  centurion::engine::json::writer err_out;
  err_out.begin_object();
  err_out.key("code").value(code);
  err_out.key("message").value("Durable interaction is terminal");
  err_out.key("retryable").value(false);
  err_out.end_object();
  evaluation.error_json_ = err_out.finish().value_or(std::string{});
  return stop_evaluation(state, interaction_failure_sentinel);
}

auto failure_result(std::string_view code, std::vector<workflow::activity_command> replayed_commands = {},
                    std::optional<std::string>                 error_json            = std::nullopt,
                    std::vector<workflow::interaction_command> replayed_interactions = {},
                    std::vector<workflow::replayed_command>    command_order         = {},
                    std::vector<workflow::liveness_decision>   replayed_liveness     = {}) -> workflow::evaluation_result {
  // Only for a stop that recorded no error of its own.
  if (!error_json) {
    centurion::engine::json::writer err_out;
    err_out.begin_object();
    err_out.key("code").value(code);
    err_out.key("message").value("Lua workflow evaluation failed");
    err_out.key("retryable").value(false);
    err_out.end_object();
    error_json = err_out.finish().value_or(std::string{});
  }
  return workflow::evaluation_result{
      .status_                = workflow::evaluation_status::failed,
      .result_json_           = std::nullopt,
      .error_json_            = std::move(error_json),
      .replayed_commands_     = std::move(replayed_commands),
      .activity_              = std::nullopt,
      .replayed_interactions_ = std::move(replayed_interactions),
      .interaction_           = std::nullopt,
      .command_order_         = std::move(command_order),
      .replayed_liveness_     = std::move(replayed_liveness),
      .liveness_decisions_    = {},
  };
}

// ---- what a failed evaluation says ------------------------------------------------------------------------------
//
// The message is kept with the run and read by people, and by a parent that waited for the run. No replay compares it.
// It is bounded and valid UTF-8, and it is made only of what the script raised and what Lua and the engine say of the
// script, none of which holds a path or an address of this process.

// The chunk name of the definition's source, as Lua shows it, and as a failure names it.
constexpr auto shown_chunk = std::string_view{R"([string "workflow"])"};
constexpr auto entry_name  = std::string_view{"workflow"};

// Where the error that reaches the top was raised.
struct raised_at {
  std::array<char, LUA_IDSIZE> source_{};
  int                          line_{};
};

// The message handler of the outermost call: notes the innermost line of the workflow's own code, and passes the error
// value on untouched. It allocates nothing.
auto note_position(lua_State* state) -> int {
  auto&     at = *static_cast<raised_at*>(lua_touserdata(state, lua_upvalueindex(1)));
  lua_Debug frame{};
  for (int level = 0; lua_getstack(state, level, &frame) != 0; ++level) {
    if (lua_getinfo(state, "Sl", &frame) != 0 && frame.currentline > 0) {
      std::ranges::copy(frame.short_src, at.source_.begin());
      at.line_ = frame.currentline;
      break;
    }
  }
  lua_settop(state, 1);
  return 1;
}

auto name_entry(std::string text) -> std::string {
  for (auto at = text.find(shown_chunk); at != std::string::npos; at = text.find(shown_chunk, at)) {
    text.replace(at, shown_chunk.size(), entry_name);
  }
  return text;
}

// `file:line: `, or nothing when no line of the workflow is known.
auto position_text(const raised_at& at) -> std::string {
  return at.line_ > 0 ? name_entry(std::format("{}:{}: ", at.source_.data(), at.line_)) : std::string{};
}

// Whether a message already starts with the file and line of the workflow's code, as Lua writes them.
auto has_position(std::string_view text, std::span<const store::definition_module> modules) -> bool {
  auto const starts = [text](std::string_view file) {
    return text.size() > file.size() + 1U && text.starts_with(file) && text[file.size()] == ':' &&
           text[file.size() + 1U] >= '0' && text[file.size() + 1U] <= '9';
  };
  return starts(entry_name) || std::ranges::any_of(modules, [&](auto const& module) { return starts(module.name_); });
}

// The value at the top of the stack as text, without running a metamethod or allocating in the state, which may be at
// its limit. A value that is no string is named by its type: Lua would show a table by its address.
auto raised_text(lua_State* state) -> std::string {
  if (lua_type(state, -1) == LUA_TSTRING) {
    std::size_t length{};
    const auto* data = lua_tolstring(state, -1, &length);
    return name_entry(cut_error_text(std::string_view(data, length)));
  }
  return std::format("the workflow raised a {}", luaL_typename(state, -1));
}

auto failure_json(std::string_view code, std::string_view message) -> std::string {
  centurion::engine::json::writer out;
  out.begin_object();
  out.key("code").value(code);
  out.key("message").value(std::string_view{cut_error_text(message)});
  out.key("retryable").value(false);
  out.end_object();
  return out.finish().value_or(std::string{});
}

auto memory_failure(const sandbox_limits& limits, std::string_view position = {}) -> std::string {
  return failure_json("lua_memory_limit",
                      std::format("{}the workflow reached its memory limit of {} bytes", position, limits.memory_bytes_));
}

auto evaluate_with(workflow::evaluation_context& context, evaluation_state& execution, host_api api, sandbox_limits limits)
    -> workflow::evaluation_result {
  execution.api_               = api;
  execution.slots_             = context.slots_;
  execution.bundle_activities_ = context.bundle_activities_;
  allocator_state allocation{.limit_ = limits.memory_bytes_};
  auto*           state = lua_newstate(limited_allocate, std::addressof(allocation), workflow_hash_seed);
  if (!state) {
    return failure_result("lua_memory_limit", {}, memory_failure(limits));
  }
  const auto                                        close_state = [](lua_State* value) { lua_close(value); };
  std::unique_ptr<lua_State, decltype(close_state)> owner(state, close_state);
  sandbox::control control{.remaining_instructions_ = limits.instructions_, .memory_limit_ = limits.memory_bytes_};
  sandbox::attach(state, control);
  lua_sethook(state, sandbox::instruction_hook, LUA_MASKCOUNT, static_cast<int>(hook_granularity));

  // `lua-5.5-v5` opens its standard-library subset and `json` before the `workflow` table is set, so
  // nothing the libraries do can touch it. Opening allocates, so it runs protected against the memory limit.
  if (since(api, host_api::durable_v5)) {
    lua_pushcfunction(state, sandbox::open_v5);
    if (lua_pcall(state, 0, 0, 0) != LUA_OK) {
      return failure_result("lua_memory_limit", {}, memory_failure(limits));
    }
  }

  if (since(api, host_api::durable_v15)) {
    lua_pushcfunction(state, sandbox::open_hash);
    if (lua_pcall(state, 0, 0, 0) != LUA_OK) {
      return failure_result("lua_memory_limit", {}, memory_failure(limits));
    }
  }

  lua_createtable(state, 0,
                  api == host_api::completion_v0                               ? 1
                  : api == host_api::durable_v1                                ? 3
                  : since(api, host_api::durable_v9)                           ? 15
                  : api == host_api::durable_v8                                ? 14
                  : api == host_api::durable_v7                                ? 12
                  : api == host_api::durable_v6                                ? 10
                  : api == host_api::durable_v4 || api == host_api::durable_v5 ? 6
                                                                               : 4);
  lua_pushlightuserdata(state, std::addressof(execution));
  lua_pushcclosure(state, complete_workflow, 1);
  lua_setfield(state, -2, "complete");
  if (api != host_api::completion_v0) {
    lua_pushlightuserdata(state, std::addressof(execution));
    lua_pushcclosure(state, workflow_input, 1);
    lua_setfield(state, -2, "input");
    lua_pushlightuserdata(state, std::addressof(execution));
    lua_pushcclosure(state, run_activity, 1);
    lua_setfield(state, -2, "activity");
    if (since(api, host_api::durable_v2)) {
      lua_pushlightuserdata(state, std::addressof(execution));
      lua_pushcclosure(state, run_interaction, 1);
      lua_setfield(state, -2, "interact");
    }
    // Registered only for `durable_v4`. An older definition therefore finds `workflow.hold` nil and
    // calling it is an ordinary "attempt to call a nil value" runtime error -- the surface it was
    // admitted with, rather than a capability it silently gained because a newer one exists.
    if (since(api, host_api::durable_v4)) {
      lua_pushlightuserdata(state, std::addressof(execution));
      lua_pushcclosure(state, hold_liveness, 1);
      lua_setfield(state, -2, "hold");
      lua_pushlightuserdata(state, std::addressof(execution));
      lua_pushcclosure(state, release_liveness, 1);
      lua_setfield(state, -2, "release");
    }
    // Registered only for `durable_v6`, so an older definition keeps the surface it was admitted with.
    if (since(api, host_api::durable_v6)) {
      for (auto const& [name, function] : std::initializer_list<std::pair<const char*, lua_CFunction>>{
               {"children", run_children}, {"child", run_child}, {"child_result", child_result}, {"start", start_detached_run}}) {
        lua_pushlightuserdata(state, std::addressof(execution));
        lua_pushcclosure(state, function, 1);
        lua_setfield(state, -2, name);
      }
    }
    // Registered from `durable_v7`.
    if (since(api, host_api::durable_v7)) {
      execution.call_options_ = true;
      for (auto const& [name, function] : std::initializer_list<std::pair<const char*, lua_CFunction>>{
               {"try_activity", try_activity}, {"fail", fail_workflow}}) {
        lua_pushlightuserdata(state, std::addressof(execution));
        lua_pushcclosure(state, function, 1);
        lua_setfield(state, -2, name);
      }
    }
    // Registered from `durable_v8`.
    if (since(api, host_api::durable_v8)) {
      for (auto const& [name, function] :
           std::initializer_list<std::pair<const char*, lua_CFunction>>{{"sleep", sleep_for}, {"sleep_until", sleep_until}}) {
        lua_pushlightuserdata(state, std::addressof(execution));
        lua_pushcclosure(state, function, 1);
        lua_setfield(state, -2, name);
      }
    }
    execution.pool_uses_ = since(api, host_api::durable_v12);
    // Registered from `durable_v13`.
    if (since(api, host_api::durable_v13)) {
      for (auto const& [name, function] : std::initializer_list<std::pair<const char*, lua_CFunction>>{
               {"slot", run_slot}, {"try_slot", try_slot}, {"has_slot", has_slot}}) {
        lua_pushlightuserdata(state, std::addressof(execution));
        lua_pushcclosure(state, function, 1);
        lua_setfield(state, -2, name);
      }
    }
    // Registered from `durable_v9`.
    if (since(api, host_api::durable_v9)) {
      lua_pushlightuserdata(state, std::addressof(execution));
      lua_pushcclosure(state, receive_signal, 1);
      lua_setfield(state, -2, "receive");
    }
  }
  lua_setglobal(state, "workflow");

  // From `durable_v10`, `require` loads the definition's frozen modules, and nothing else.
  if (since(api, host_api::durable_v10)) {
    install_require(state, context.definition_.modules_);
  }

  raised_at at{};
  lua_pushlightuserdata(state, std::addressof(at));
  lua_pushcclosure(state, note_position, 1);
  const auto handler = lua_gettop(state);
  const auto load_status =
      luaL_loadbufferx(state, context.definition_.source_.data(), context.definition_.source_.size(), "workflow", "t");
  if (load_status != LUA_OK) {
    if (load_status == LUA_ERRMEM) {
      return failure_result("lua_memory_limit", {}, memory_failure(limits));
    }
    return failure_result("invalid_workflow_source", {}, failure_json("invalid_workflow_source", raised_text(state)));
  }
  const auto runtime_status = lua_pcall(state, 0, 0, handler);
  if (runtime_status != LUA_OK) {
    // The decision a boundary recorded, not the error value that reached the top: on v5 a `__close` handler runs
    // during the unwind and may raise something else, which must not change where the evaluation stopped.
    if (control.unwinding_ == sandbox::unwind::boundary) {
      const auto* sentinel = control.boundary_;
      if (sentinel == std::addressof(activity_boundary_sentinel)) {
        return workflow::evaluation_result{
            .status_                = workflow::evaluation_status::schedule_activity,
            .result_json_           = std::nullopt,
            .error_json_            = std::nullopt,
            .replayed_commands_     = std::move(execution.replayed_commands_),
            .activity_              = std::move(execution.activity_),
            .replayed_interactions_ = std::move(execution.replayed_interactions_),
            .interaction_           = std::nullopt,
            .command_order_         = std::move(execution.command_order_),
            .replayed_liveness_     = std::move(execution.replayed_liveness_),
            .liveness_decisions_    = std::move(execution.liveness_decisions_),
        };
      }
      if (sentinel == std::addressof(interaction_boundary_sentinel)) {
        return workflow::evaluation_result{
            .status_                = workflow::evaluation_status::request_interaction,
            .result_json_           = std::nullopt,
            .error_json_            = std::nullopt,
            .replayed_commands_     = std::move(execution.replayed_commands_),
            .activity_              = std::nullopt,
            .replayed_interactions_ = std::move(execution.replayed_interactions_),
            .interaction_           = std::move(execution.interaction_),
            .command_order_         = std::move(execution.command_order_),
            .replayed_liveness_     = std::move(execution.replayed_liveness_),
            .liveness_decisions_    = std::move(execution.liveness_decisions_),
        };
      }
      if (sentinel == std::addressof(interaction_pending_sentinel)) {
        return workflow::evaluation_result{
            .status_                = workflow::evaluation_status::waiting_interaction,
            .result_json_           = std::nullopt,
            .error_json_            = std::nullopt,
            .replayed_commands_     = std::move(execution.replayed_commands_),
            .activity_              = std::nullopt,
            .replayed_interactions_ = std::move(execution.replayed_interactions_),
            .interaction_           = std::nullopt,
            .command_order_         = std::move(execution.command_order_),
            .replayed_liveness_     = std::move(execution.replayed_liveness_),
            .liveness_decisions_    = std::move(execution.liveness_decisions_),
        };
      }
      if (sentinel == std::addressof(children_boundary_sentinel) || sentinel == std::addressof(detached_boundary_sentinel)) {
        const auto children = sentinel == std::addressof(children_boundary_sentinel);
        return workflow::evaluation_result{
            .status_      = children ? workflow::evaluation_status::start_children : workflow::evaluation_status::start_detached,
            .result_json_ = std::nullopt,
            .error_json_  = std::nullopt,
            .replayed_commands_     = std::move(execution.replayed_commands_),
            .activity_              = std::nullopt,
            .replayed_interactions_ = std::move(execution.replayed_interactions_),
            .interaction_           = std::nullopt,
            .command_order_         = std::move(execution.command_order_),
            .replayed_liveness_     = std::move(execution.replayed_liveness_),
            .liveness_decisions_    = std::move(execution.liveness_decisions_),
            .replayed_children_     = {},
            .children_              = children ? std::move(execution.children_) : std::nullopt,
            .replayed_starts_       = {},
            .detached_start_        = children ? std::nullopt : std::move(execution.detached_start_),
        };
      }
      if (sentinel == std::addressof(timer_boundary_sentinel)) {
        return workflow::evaluation_result{
            .status_                = workflow::evaluation_status::sleep,
            .result_json_           = std::nullopt,
            .error_json_            = std::nullopt,
            .replayed_commands_     = std::move(execution.replayed_commands_),
            .activity_              = std::nullopt,
            .replayed_interactions_ = std::move(execution.replayed_interactions_),
            .interaction_           = std::nullopt,
            .command_order_         = std::move(execution.command_order_),
            .replayed_liveness_     = std::move(execution.replayed_liveness_),
            .liveness_decisions_    = std::move(execution.liveness_decisions_),
            .timer_                 = std::move(execution.timer_),
        };
      }
      if (sentinel == std::addressof(signal_boundary_sentinel)) {
        return workflow::evaluation_result{
            .status_                = workflow::evaluation_status::receive_signal,
            .result_json_           = std::nullopt,
            .error_json_            = std::nullopt,
            .replayed_commands_     = std::move(execution.replayed_commands_),
            .activity_              = std::nullopt,
            .replayed_interactions_ = std::move(execution.replayed_interactions_),
            .interaction_           = std::nullopt,
            .command_order_         = std::move(execution.command_order_),
            .replayed_liveness_     = std::move(execution.replayed_liveness_),
            .liveness_decisions_    = std::move(execution.liveness_decisions_),
            .signal_                = std::move(execution.signal_),
        };
      }
      if (sentinel == std::addressof(child_failure_sentinel)) {
        return failure_result("child_failed", std::move(execution.replayed_commands_), std::move(execution.error_json_),
                              std::move(execution.replayed_interactions_), std::move(execution.command_order_),
                              std::move(execution.replayed_liveness_));
      }
      if (sentinel == std::addressof(interaction_failure_sentinel)) {
        return failure_result("interaction_terminal", std::move(execution.replayed_commands_), std::move(execution.error_json_),
                              std::move(execution.replayed_interactions_), std::move(execution.command_order_),
                              std::move(execution.replayed_liveness_));
      }
      if (sentinel == std::addressof(activity_failure_sentinel) || sentinel == std::addressof(invalid_history_sentinel)) {
        return failure_result("activity_failed", std::move(execution.replayed_commands_), std::move(execution.error_json_),
                              std::move(execution.replayed_interactions_), std::move(execution.command_order_),
                              std::move(execution.replayed_liveness_));
      }
      if (sentinel == std::addressof(invalid_argument_sentinel) || sentinel == std::addressof(workflow_failed_sentinel)) {
        return failure_result(sentinel == std::addressof(invalid_argument_sentinel) ? "invalid_argument" : "workflow_failed",
                              std::move(execution.replayed_commands_), std::move(execution.error_json_),
                              std::move(execution.replayed_interactions_), std::move(execution.command_order_),
                              std::move(execution.replayed_liveness_));
      }
      if (sentinel == std::addressof(contract_refused_sentinel)) {
        return failure_result("contract_refused", std::move(execution.replayed_commands_), std::move(execution.error_json_),
                              std::move(execution.replayed_interactions_), std::move(execution.command_order_),
                              std::move(execution.replayed_liveness_));
      }
    }
    const auto out_of_memory = runtime_status == LUA_ERRMEM || control.unwinding_ == sandbox::unwind::memory;
    auto       error_json    = std::string{};
    if (out_of_memory) {
      error_json = memory_failure(limits, position_text(at));
    } else if (control.unwinding_ == sandbox::unwind::budget) {
      error_json = failure_json("lua_runtime_error", std::format("{}the workflow reached its limit of {} instructions",
                                                                 position_text(at), limits.instructions_));
    } else {
      auto message = raised_text(state);
      if (!has_position(message, context.definition_.modules_)) {
        message.insert(0, position_text(at));
      }
      error_json = failure_json("lua_runtime_error", message);
    }
    return failure_result(out_of_memory ? "lua_memory_limit" : "lua_runtime_error", std::move(execution.replayed_commands_),
                          std::move(error_json), std::move(execution.replayed_interactions_),
                          std::move(execution.command_order_));
  }
  if (!execution.result_json_) {
    return failure_result("workflow_incomplete", std::move(execution.replayed_commands_),
                          failure_json("workflow_incomplete", "the workflow ended without calling workflow.complete"),
                          std::move(execution.replayed_interactions_), std::move(execution.command_order_),
                          std::move(execution.replayed_liveness_));
  }
  if (!centurion::engine::json::document::parse(*execution.result_json_)) {
    return failure_result("invalid_workflow_result", std::move(execution.replayed_commands_),
                          failure_json("invalid_workflow_result", "the result given to workflow.complete is not JSON"),
                          std::move(execution.replayed_interactions_), std::move(execution.command_order_),
                          std::move(execution.replayed_liveness_));
  }
  return workflow::evaluation_result{
      .status_                = workflow::evaluation_status::completed,
      .result_json_           = std::move(execution.result_json_),
      .error_json_            = std::nullopt,
      .replayed_commands_     = std::move(execution.replayed_commands_),
      .activity_              = std::nullopt,
      .replayed_interactions_ = std::move(execution.replayed_interactions_),
      .interaction_           = std::nullopt,
      .command_order_         = std::move(execution.command_order_),
      .replayed_liveness_     = std::move(execution.replayed_liveness_),
      .liveness_decisions_    = std::move(execution.liveness_decisions_),
  };
}

auto evaluate(workflow::evaluation_context context, host_api api, sandbox_limits limits, const contract_resolver* resolver)
    -> workflow::evaluation_result {
  evaluation_state execution{
      .input_json_            = context.run_.input_json_,
      .activities_            = context.activities_,
      .interactions_          = context.interactions_,
      .replayed_commands_     = {},
      .activity_              = std::nullopt,
      .replayed_interactions_ = {},
      .interaction_           = std::nullopt,
      .command_order_         = {},
      .command_keys_          = {},
      .activity_ordinal_      = 0,
      .interaction_ordinal_   = 0,
      .liveness_journal_      = context.liveness_journal_,
      .replayed_liveness_     = {},
      .liveness_decisions_    = {},
      .liveness_ordinal_      = 0,
      .result_json_           = std::nullopt,
      .error_json_            = std::nullopt,
      .contract_resolver_     = resolver,
      .child_groups_          = context.child_groups_,
      .detached_starts_       = context.detached_starts_,
      .timers_                = context.timers_,
      .signals_               = context.signals_,
  };
  auto result = evaluate_with(context, execution, api, limits);
  // Every disposition carries the groups and starts it replayed, failures included, so the worker can check them.
  result.replayed_children_ = std::move(execution.replayed_children_);
  result.replayed_starts_   = std::move(execution.replayed_starts_);
  result.replayed_timers_   = std::move(execution.replayed_timers_);
  result.replayed_signals_  = std::move(execution.replayed_signals_);
  return result;
}

} // namespace

auto language_version() noexcept -> std::string_view {
  return "5.5";
}

auto engine_version(host_api api) noexcept -> std::string_view {
  switch (api) {
  case host_api::completion_v0:
    return "lua-5.5";
  case host_api::durable_v1:
    return "lua-5.5-v1";
  case host_api::durable_v2:
    return "lua-5.5-v2";
  case host_api::durable_v3:
    return "lua-5.5-v3";
  case host_api::durable_v4:
    return "lua-5.5-v4";
  case host_api::durable_v5:
    return "lua-5.5-v5";
  case host_api::durable_v6:
    return "lua-5.5-v6";
  case host_api::durable_v7:
    return "lua-5.5-v7";
  case host_api::durable_v8:
    return "lua-5.5-v8";
  case host_api::durable_v9:
    return "lua-5.5-v9";
  case host_api::durable_v10:
    return "lua-5.5-v10";
  case host_api::durable_v11:
    return "lua-5.5-v11";
  case host_api::durable_v12:
    return "lua-5.5-v12";
  case host_api::durable_v13:
    return "lua-5.5-v13";
  case host_api::durable_v15:
    return "lua-5.5-v15";
  }
  std::unreachable();
}

auto make_evaluator(sandbox_limits limits) -> std::expected<workflow::evaluator, std::string> {
  return make_evaluator(host_api::completion_v0, limits);
}

auto make_evaluator(host_api api, sandbox_limits limits) -> std::expected<workflow::evaluator, std::string> {
  if (since(api, host_api::durable_v3)) {
    return std::unexpected(std::format("the {} host surface requires a contract resolver", engine_version(api)));
  }
  if (limits.memory_bytes_ < 64U * 1024U || limits.instructions_ < hook_granularity) {
    return std::unexpected("Lua sandbox requires at least 64 KiB and at least 1000 instructions");
  }
  return workflow::evaluator([api, limits](workflow::evaluation_context context) -> async::task<workflow::evaluation_result> {
    co_await async::reschedule();
    co_return evaluate(std::move(context), api, limits, nullptr);
  });
}

auto make_evaluator(host_api api, contract_resolver resolver, sandbox_limits limits)
    -> std::expected<workflow::evaluator, std::string> {
  if (!since(api, host_api::durable_v3)) {
    return std::unexpected("a contract resolver is accepted only for the durable_v3 and later host surfaces");
  }
  if (!resolver) {
    return std::unexpected(std::format("the {} host surface requires a non-empty contract resolver", engine_version(api)));
  }
  if (limits.memory_bytes_ < 64U * 1024U || limits.instructions_ < hook_granularity) {
    return std::unexpected("Lua sandbox requires at least 64 KiB and at least 1000 instructions");
  }
  return workflow::evaluator([api, resolver = std::move(resolver),
                              limits](workflow::evaluation_context context) -> async::task<workflow::evaluation_result> {
    co_await async::reschedule();
    co_return evaluate(std::move(context), api, limits, std::addressof(resolver));
  });
}

auto make_contract_resolver(const extension::registry& source, std::unordered_map<std::string, std::string> contract_ids)
    -> contract_resolver {
  return [&source, contract_ids = std::move(contract_ids)](std::string_view qualified_name) -> contract_lookup {
    auto descriptor = source.find_descriptor(qualified_name);
    if (!descriptor) {
      return contract_lookup{.registered_ = false, .authorized_ = false};
    }
    const auto authorized = source.is_authorized(qualified_name);
    const auto found      = contract_ids.find(std::string(qualified_name));
    return contract_lookup{
        .registered_  = true,
        .authorized_  = authorized,
        .effect_      = descriptor->effect_,
        .contract_id_ = (authorized && found != contract_ids.end()) ? std::optional{found->second} : std::nullopt,
    };
  };
}

// ---- Lua activities ----------------------------------------------------------------------------------------------

namespace {

// The boundary a once call raises when its outcome is unclear and it has no check: not catchable by `pcall`.
constinit char unclear_call_sentinel{};

struct activity_state {
  const activity_bridge*                        bridge_{};
  std::optional<std::string>                    result_json_;
  std::optional<capability::capability_failure> unclear_;
};

auto activity_of(lua_State* state) -> activity_state& {
  return *static_cast<activity_state*>(lua_touserdata(state, lua_upvalueindex(1)));
}

auto failure_text(const capability::capability_failure& failure) -> std::string {
  json::writer out;
  out.begin_object();
  out.key("code").value(std::string_view{failure.code_});
  out.key("message").value(std::string_view{failure.message_});
  out.key("retryable").value(failure.retryable_);
  out.end_object();
  return out.finish().value_or(std::string{R"({"code":"internal","message":"","retryable":false})"});
}

// Raises a failure value, `{code = …, message = …, retryable = …}`, that `pcall` can catch.
auto raise_failure(lua_State* state, const capability::capability_failure& failure) -> int {
  lua_createtable(state, 0, 3);
  lua_pushlstring(state, failure.code_.data(), failure.code_.size());
  lua_setfield(state, -2, "code");
  lua_pushlstring(state, failure.message_.data(), failure.message_.size());
  lua_setfield(state, -2, "message");
  lua_pushboolean(state, failure.retryable_ ? 1 : 0);
  lua_setfield(state, -2, "retryable");
  return lua_error(state);
}

auto push_value(lua_State* state, const capability::capability_result& result) -> void {
  auto text = json::minify(result.value_.root());
  if (!text) {
    luaL_error(state, "capability.call: the capability returned a value that isn't JSON");
    return;
  }
  sandbox::push_json_text(state, *text, "capability.call");
}

// `capability.call(name, input, options)`.
auto call_capability(lua_State* state) -> int {
  sandbox::refuse_while_unwinding(state, "capability.call");
  auto&       activity = activity_of(state);
  std::size_t length{};
  const auto* raw_name = luaL_checklstring(state, 1, &length);
  auto const  name     = std::string(raw_name, length);
  luaL_checkany(state, 2);
  auto const input_json = lua_isnil(state, 2) ? std::string{"null"} : sandbox::encode_json_value(state, 2);

  capability::call_options options;
  bool                     has_check = false;
  if (!lua_isnoneornil(state, 3)) {
    luaL_checktype(state, 3, LUA_TTABLE);
    auto unknown = unknown_keys(state, 3, {"again", "check", "fresh", "once", "unclear"});
    if (!unknown.empty()) {
      return luaL_error(state, "capability.call: unknown option '%s'", unknown.front().c_str());
    }
    auto flag = [&](const char* key) {
      lua_getfield(state, 3, key);
      if (!lua_isnil(state, -1) && !lua_isboolean(state, -1)) {
        luaL_error(state, "capability.call: option '%s' must be a boolean", key);
      }
      auto const set = lua_toboolean(state, -1) != 0;
      lua_pop(state, 1);
      return set;
    };
    auto const again = flag("again");
    auto const once  = flag("once");
    if (again && once) {
      return luaL_error(state, "capability.call: a call can't be both 'again' and 'once'");
    }
    if (again) {
      options.rule_ = capability::call_default::run_again;
    }
    if (once) {
      options.rule_ = capability::call_default::once;
    }
    options.fresh_ = flag("fresh");
    lua_getfield(state, 3, "unclear");
    if (!lua_isnil(state, -1)) {
      auto const* text   = lua_isstring(state, -1) != 0 ? lua_tostring(state, -1) : nullptr;
      auto        parsed = text == nullptr ? std::optional<store::unclear_call>{} : store::parse_unclear_call(text);
      if (!parsed) {
        return luaL_error(state, "capability.call: option 'unclear' must be \"park\" or \"fail\"");
      }
      options.unclear_ = *parsed;
    }
    lua_pop(state, 1);
    lua_getfield(state, 3, "check");
    if (!lua_isnil(state, -1)) {
      luaL_checktype(state, -1, LUA_TFUNCTION);
      has_check = true;
    }
    lua_pop(state, 1);
  }

  auto input = json::document::parse(input_json);
  if (!input) {
    return luaL_error(state, "capability.call: the input isn't JSON");
  }
  auto outcome = activity.bridge_->call_(name, input->root(), options);
  if (!outcome && outcome.error().code_ == "outcome_unclear") {
    if (!has_check) {
      activity.unclear_ = std::move(outcome.error());
      return sandbox::raise_boundary(state, std::addressof(unclear_call_sentinel));
    }
    // The check decides: it is told the call's input, and says whether the call happened.
    lua_getfield(state, 3, "check");
    sandbox::push_json_text(state, input_json, "capability.call");
    lua_call(state, 1, 1);
    if (!lua_istable(state, -1)) {
      return luaL_error(state, "capability.call: a check returns {happened = true, value = ...} or {happened = false}");
    }
    lua_getfield(state, -1, "happened");
    if (!lua_isboolean(state, -1)) {
      return luaL_error(state, "capability.call: a check's 'happened' must be a boolean");
    }
    auto const happened = lua_toboolean(state, -1) != 0;
    lua_pop(state, 1);
    if (happened) {
      lua_getfield(state, -1, "value");
      auto const value_json = lua_isnil(state, -1) ? std::string{"null"} : sandbox::encode_json_value(state, -1);
      lua_pop(state, 2);
      auto value = json::document::parse(value_json);
      if (!value) {
        return luaL_error(state, "capability.call: a check's value isn't JSON");
      }
      outcome = activity.bridge_->record_checked_(name, input->root(), value->root());
    } else {
      lua_pop(state, 1);
      options.checked_ = true;
      outcome          = activity.bridge_->call_(name, input->root(), options);
    }
  }
  if (!outcome) {
    return raise_failure(state, outcome.error());
  }
  push_value(state, *outcome);
  return 1;
}

// Everything below runs protected: an activity's code can be at its memory limit, or have made a value that raises
// when it is touched, and an error outside a protected call ends the process.

// What a Lua activity's state is given before its code runs.
struct activity_setup {
  activity_state*                              activity_{};
  const std::vector<store::definition_module>* modules_{};
  std::string_view                             input_json_{};
  bool                                         hash_{}; // Whether the surface has `hash`.
};

// Sets `capability`, `require`, `hash` from the second surface, and `input`, the activity's input decoded. Argument 1 is the
// `activity_setup`.
auto prepare_activity(lua_State* state) -> int {
  auto const& setup = *static_cast<const activity_setup*>(lua_touserdata(state, 1));
  lua_createtable(state, 0, 1);
  lua_pushlightuserdata(state, setup.activity_);
  lua_pushcclosure(state, call_capability, 1);
  lua_setfield(state, -2, "call");
  lua_setglobal(state, "capability");
  if (setup.hash_) {
    sandbox::open_hash(state);
  }
  install_require(state, *setup.modules_);
  sandbox::push_json_text(state, setup.input_json_, "the activity's input");
  lua_setglobal(state, "input");
  return 0;
}

// Runs the activity's chunk, argument 1, and keeps its value as canonical JSON in argument 2, the `activity_state`.
auto activity_main(lua_State* state) -> int {
  auto& activity = *static_cast<activity_state*>(lua_touserdata(state, 2));
  lua_pushvalue(state, 1);
  lua_call(state, 0, 1);
  activity.result_json_ = lua_isnil(state, -1) ? std::string{"null"} : sandbox::encode_json_value(state, -1);
  return 0;
}

// The value an activity raised, as far as its failure keeps it.
struct raised_value {
  std::string code_{};
  std::string message_{};
  bool        retryable_{};
};

// Reads argument 1, the raised value, into argument 2, a `raised_value`, without running a metamethod.
auto read_raised(lua_State* state) -> int {
  auto&      raised = *static_cast<raised_value*>(lua_touserdata(state, 2));
  auto const text   = [state](int index) {
    std::size_t length{};
    const auto* data = lua_type(state, index) == LUA_TSTRING ? lua_tolstring(state, index, &length) : nullptr;
    return data != nullptr ? cut_error_text(std::string_view(data, length)) : std::string{};
  };
  if (lua_istable(state, 1)) {
    auto const field = [state](char const* name) {
      lua_pushstring(state, name);
      lua_rawget(state, 1);
    };
    field("code");
    raised.code_ = text(-1);
    if (!raised.code_.empty()) {
      field("message");
      raised.message_ = text(-1);
      field("retryable");
      raised.retryable_ = lua_toboolean(state, -1) != 0;
      return 0;
    }
  }
  raised.code_ = "activity_error";
  raised.message_ =
      lua_type(state, 1) == LUA_TSTRING ? text(1) : std::format("the activity raised a {}", luaL_typename(state, 1));
  return 0;
}

// The bytes of the UTF-8 character @p text starts with, or 0 when it starts with none: no overlong form, no
// surrogate, nothing above U+10FFFF.
auto utf8_character(std::string_view text) -> std::size_t {
  auto const byte = [text](std::size_t at) { return static_cast<unsigned>(static_cast<unsigned char>(text[at])); };
  auto const lead = byte(0);
  if (lead < 0x80U) {
    return 1;
  }
  auto const length = lead >= 0xC2U && lead <= 0xDFU   ? std::size_t{2}
                      : lead >= 0xE0U && lead <= 0xEFU ? std::size_t{3}
                      : lead >= 0xF0U && lead <= 0xF4U ? std::size_t{4}
                                                       : std::size_t{0};
  if (length == 0 || text.size() < length) {
    return 0;
  }
  for (std::size_t at = 1; at < length; ++at) {
    if ((byte(at) & 0xC0U) != 0x80U) {
      return 0;
    }
  }
  auto const second = byte(1);
  if ((lead == 0xE0U && second < 0xA0U) || (lead == 0xEDU && second > 0x9FU) || (lead == 0xF0U && second < 0x90U) ||
      (lead == 0xF4U && second > 0x8FU)) {
    return 0;
  }
  return length;
}

auto failed_outcome(std::string_view code, std::string_view message, bool retryable) -> activity_outcome {
  auto failure =
      capability::capability_failure{.code_ = cut_error_text(code), .message_ = cut_error_text(message), .retryable_ = retryable};
  auto outcome        = activity_outcome{};
  outcome.ending_     = activity_ending::failed;
  outcome.error_json_ = failure_text(failure);
  outcome.retryable_  = retryable;
  return outcome;
}

auto out_of_memory(activity_limits limits) -> activity_outcome {
  return failed_outcome("resource_exhausted",
                        std::format("the activity's memory limit of {} bytes was reached", limits.memory_bytes_), true);
}

// The activity's own error: a table with a string `code` of its own is a failure value; anything else is
// `activity_error`.
auto raised_outcome(lua_State* state, activity_limits limits) -> activity_outcome {
  auto raised = raised_value{};
  lua_pushcfunction(state, read_raised);
  lua_pushvalue(state, -2);
  lua_pushlightuserdata(state, std::addressof(raised));
  if (lua_pcall(state, 2, 0, 0) != LUA_OK) {
    return out_of_memory(limits);
  }
  return failed_outcome(raised.code_, raised.message_, raised.retryable_);
}

} // namespace

auto cut_error_text(std::string_view text) -> std::string {
  constexpr auto note        = std::string_view{" [cut]"};
  constexpr auto replacement = std::string_view{"\xef\xbf\xbd"}; // U+FFFD
  auto           kept        = std::string{};
  auto           read        = std::size_t{0};
  // No further than the limit needs: the text can be most of a state's memory.
  while (read < text.size() && kept.size() <= activity_error_text_bytes) {
    if (auto const length = utf8_character(text.substr(read)); length != 0) {
      kept += text.substr(read, length);
      read += length;
    } else {
      kept += replacement;
      ++read;
    }
  }
  if (kept.size() <= activity_error_text_bytes) {
    return kept;
  }
  auto length = activity_error_text_bytes - note.size();
  // Back over a character's continuation bytes, so that the text stays UTF-8.
  while (length > 0 && (static_cast<unsigned char>(kept[length]) & 0xC0U) == 0x80U) {
    --length;
  }
  kept.resize(length);
  kept += note;
  return kept;
}

auto serves_activity_surface(std::string_view surface) noexcept -> bool {
  return surface == activity_surface_v1 || surface == activity_surface_v2;
}

auto check_activity_source(std::string_view source, std::string_view chunk) -> std::optional<std::string> {
  allocator_state allocation{.limit_ = activity_limits{}.memory_bytes_};
  auto*           state = lua_newstate(limited_allocate, std::addressof(allocation), workflow_hash_seed);
  if (!state) {
    return "there is no memory to read it";
  }
  const auto                                        close_state = [](lua_State* value) { lua_close(value); };
  std::unique_ptr<lua_State, decltype(close_state)> owner(state, close_state);
  auto const                                        name = std::format("={}", chunk);
  if (luaL_loadbufferx(state, source.data(), source.size(), name.c_str(), "t") == LUA_OK) {
    return std::nullopt;
  }
  auto const* text = lua_tostring(state, -1);
  return cut_error_text(text != nullptr ? text : "it does not load");
}

auto run_activity(const store::lua_activity_code& code, std::string_view input_json, const activity_bridge& bridge,
                  activity_limits limits, std::stop_token stop, std::string_view chunk) -> activity_outcome {
  if (!serves_activity_surface(code.surface_)) {
    return failed_outcome("unsupported_activity_surface",
                          std::format("this engine doesn't run activities written for {}", code.surface_), false);
  }
  allocator_state allocation{.limit_ = limits.memory_bytes_};
  auto*           state = lua_newstate(limited_allocate, std::addressof(allocation), workflow_hash_seed);
  if (!state) {
    return out_of_memory(limits);
  }
  const auto                                        close_state = [](lua_State* value) { lua_close(value); };
  std::unique_ptr<lua_State, decltype(close_state)> owner(state, close_state);
  sandbox::control control{.remaining_instructions_ = limits.instructions_, .memory_limit_ = limits.memory_bytes_};
  control.cancellation_ = std::move(stop);
  sandbox::attach(state, control);
  lua_sethook(state, sandbox::instruction_hook, LUA_MASKCOUNT, static_cast<int>(sandbox::hook_granularity));

  lua_pushcfunction(state, sandbox::open_v5);
  if (lua_pcall(state, 0, 0, 0) != LUA_OK) {
    return out_of_memory(limits);
  }
  activity_state activity{.bridge_ = std::addressof(bridge), .result_json_ = std::nullopt, .unclear_ = std::nullopt};
  auto const     setup = activity_setup{.activity_   = std::addressof(activity),
                                        .modules_    = &code.modules_,
                                        .input_json_ = input_json,
                                        .hash_       = code.surface_ == activity_surface_v2};
  lua_pushcfunction(state, prepare_activity);
  lua_pushlightuserdata(state, const_cast<activity_setup*>(std::addressof(setup)));
  if (auto const prepared = lua_pcall(state, 1, 0, 0); prepared != LUA_OK) {
    return prepared == LUA_ERRMEM ? out_of_memory(limits)
                                  : failed_outcome("invalid_input", "the activity's input isn't JSON", false);
  }

  lua_pushcfunction(state, activity_main);
  auto const chunk_name = std::format("={}", chunk);
  if (auto const loaded = luaL_loadbufferx(state, code.source_.data(), code.source_.size(), chunk_name.c_str(), "t");
      loaded != LUA_OK) {
    if (loaded == LUA_ERRMEM) {
      return out_of_memory(limits);
    }
    return failed_outcome("invalid_activity_source", lua_tostring(state, -1) != nullptr ? lua_tostring(state, -1) : "", false);
  }
  lua_pushlightuserdata(state, std::addressof(activity));
  auto const status = lua_pcall(state, 2, 0, 0);
  if (status == LUA_OK && activity.result_json_) {
    auto outcome         = activity_outcome{};
    outcome.ending_      = activity_ending::succeeded;
    outcome.result_json_ = std::move(*activity.result_json_);
    return outcome;
  }
  // The engine's own unwinds first: they decide, whatever error value reached the top.
  switch (control.unwinding_) {
  case sandbox::unwind::boundary:
    if (control.boundary_ == std::addressof(unclear_call_sentinel) && activity.unclear_) {
      auto outcome          = activity_outcome{};
      outcome.ending_       = activity_ending::unclear;
      outcome.unclear_      = activity.unclear_->unclear_.value_or(store::unclear_call::park);
      outcome.unclear_json_ = failure_text(*activity.unclear_);
      return outcome;
    }
    return failed_outcome("activity_error", "the activity stopped at an unknown boundary", false);
  case sandbox::unwind::budget:
    return failed_outcome("resource_exhausted",
                          std::format("the activity's instruction limit of {} was reached", limits.instructions_), true);
  case sandbox::unwind::memory:
    return out_of_memory(limits);
  case sandbox::unwind::stopped:
    return failed_outcome("cancelled", "the attempt was stopped", true);
  case sandbox::unwind::none:
    break;
  }
  if (status == LUA_ERRMEM) {
    return out_of_memory(limits);
  }
  return raised_outcome(state, limits);
}

} // namespace centurion::engine::lua
