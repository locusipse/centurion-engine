/// @file
/// @brief The evaluator's sandbox controls, and the `lua-5.5-v5` standard-library subset and `json` table.
///
/// An internal partition: the Lua module's implementation units import it; consumers never see it. It holds what
/// both the evaluator and the v5 library functions must agree on: the instruction budget, and which of the
/// engine's own unwinds (a durable boundary, the budget, the memory limit) is in progress, so `pcall` can
/// refuse to catch one without reading error messages.
module;

#include <lua.h>

module centurion.engine.lua:sandbox;

import std;

/// @cond internal
namespace centurion::engine::lua::sandbox {

/// Which of the engine's own unwinds is in progress. Set once; an evaluation never recovers from one.
enum class unwind : std::uint8_t {
  none,     ///< Nothing: an error now is the script's own, and `pcall` may catch it.
  boundary, ///< A host call reached a durable boundary; `boundary_` names it.
  budget,   ///< The instruction budget ran out.
  memory,   ///< The memory limit was reached.
  stopped,  ///< A Lua activity's attempt was cancelled or timed out.
};

/// The compiled `regex` patterns of one evaluation. Defined where RE2 is included.
struct regex_cache;

/// Destroys a `regex_cache`.
struct regex_cache_deleter {
  /// Destroys @p cache.
  auto operator()(regex_cache* cache) const noexcept -> void;
};

/// Per-evaluation limits and unwinding state, reachable from the `lua_State`'s extra space.
struct control {
  std::uint64_t   remaining_instructions_{}; ///< Instructions left in the budget.
  std::size_t     memory_limit_{};           ///< The allocator ceiling, which also bounds `json.encode`'s output.
  unwind          unwinding_{unwind::none};  ///< The engine's unwind in progress, if any.
  void const*     boundary_{};               ///< For `unwind::boundary`, the sentinel the evaluation stopped with.
  std::stop_token cancellation_{};           ///< For a Lua activity, its attempt's stop: the hook ends the code when it fires.
  std::unique_ptr<regex_cache, regex_cache_deleter> regexes_{}; ///< Compiled patterns, created on first use.
};

/// VM instructions between two instruction-hook calls.
inline constexpr auto hook_granularity = std::uint64_t{1000};

/// String bytes, read or written by a v5 library function, that cost one instruction.
inline constexpr auto bytes_per_instruction = std::size_t{16};

/// Stores @p evaluation in @p state's extra space.
auto attach(lua_State* state, control& evaluation) noexcept -> void;

/// Returns the control attached to @p state.
auto control_of(lua_State* state) noexcept -> control&;

/// Marks the budget as exhausted and raises an error no `pcall` catches.
auto raise_budget(lua_State* state) -> int;

/// Marks a durable boundary and raises @p sentinel. A boundary already in progress is kept, so code that runs
/// during the unwind (a `__close` handler) cannot replace the decision the evaluation stopped at.
auto raise_boundary(lua_State* state, void const* sentinel) -> int;

/// Raises an error if the evaluation is already unwinding: the host surface refuses to act mid-unwind.
auto refuse_while_unwinding(lua_State* state, char const* function) -> void;

/// Charges @p instructions to the budget, raising the budget error when they don't fit.
auto charge(lua_State* state, std::uint64_t instructions) -> void;

/// The instruction hook: charges `hook_granularity` per call.
auto instruction_hook(lua_State* state, lua_Debug* debug) -> void;

/// Decodes the JSON text @p text and pushes it as `json.decode` would, raising a Lua error that names @p context when
/// it isn't JSON.
auto push_json_text(lua_State* state, std::string_view text, char const* context) -> void;

/// Encodes the value at @p index as canonical JSON, as `json.encode` does, raising a Lua error when it isn't a JSON
/// value.
auto encode_json_value(lua_State* state, int index) -> std::string;

/// Pushes the `regex` table of `lua-5.5-v5`.
auto push_regex_table(lua_State* state) -> void;

/// Opens the `lua-5.5-v5` global environment: the standard-library subset and `json`. A `lua_CFunction`, run
/// under `lua_pcall` so running out of memory while opening is an ordinary evaluation failure.
auto open_v5(lua_State* state) -> int;

/// Sets the global `hash`, of `lua-5.5-v15` and `lua-5.5-activity-v2`. A `lua_CFunction`, run under `lua_pcall` as
/// `open_v5` is.
auto open_hash(lua_State* state) -> int;

} // namespace centurion::engine::lua::sandbox
/// @endcond
