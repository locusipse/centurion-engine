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

struct allocator_state {
  std::size_t used_{};
  std::size_t limit_{};
};

struct evaluation_state {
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
};

int activity_boundary_sentinel;
int activity_failure_sentinel;
int invalid_history_sentinel;
int contract_refused_sentinel;
int interaction_boundary_sentinel;
int interaction_pending_sentinel;
int interaction_failure_sentinel;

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

auto run_activity(lua_State* state) -> int {
  sandbox::refuse_while_unwinding(state, "workflow.activity");
  auto& evaluation = *static_cast<evaluation_state*>(lua_touserdata(state, lua_upvalueindex(1)));
  if (evaluation.result_json_) {
    return luaL_error(state, "workflow.activity cannot be called after workflow.complete");
  }
  std::size_t command_key_length{};
  std::size_t activity_type_length{};
  std::size_t input_length{};
  const auto* command_key   = luaL_checklstring(state, 1, &command_key_length);
  const auto* activity_type = luaL_checklstring(state, 2, &activity_type_length);
  const auto* input         = luaL_checklstring(state, 3, &input_length);
  if (command_key_length == 0U || activity_type_length == 0U) {
    return luaL_error(state, "workflow.activity requires non-empty command key and activity type");
  }
  std::string input_json(input, input_length);
  const auto  valid_input = centurion::engine::json::document::parse(input_json).has_value();
  if (!valid_input) {
    return luaL_error(state, "workflow.activity input must be valid JSON");
  }
  workflow::activity_command command{
      .command_key_                = std::string(command_key, command_key_length),
      .activity_type_              = std::string(activity_type, activity_type_length),
      .effect_                     = store::activity_effect::pure,
      .idempotency_key_            = std::nullopt,
      .reconciliation_policy_json_ = "{}",
      .late_result_policy_json_    = "{}",
      .input_json_                 = std::move(input_json),
      .input_sha256_               = crypto::sha256_hex(std::string_view(input, input_length)),
      .retry_policy_json_          = R"json({"max_attempts":1})json",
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
    if (evaluation.contract_resolver_) {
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
  if (evaluation.contract_resolver_) {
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

/**
 * @brief Shared body of `workflow.hold` and `workflow.release` (ADR-0054, task 6739).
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

auto evaluate(workflow::evaluation_context context, host_api api, sandbox_limits limits, const contract_resolver* resolver)
    -> workflow::evaluation_result {
  allocator_state allocation{.limit_ = limits.memory_bytes_};
  auto*           state = lua_newstate(limited_allocate, std::addressof(allocation), workflow_hash_seed);
  if (!state) {
    return failure_result("lua_memory_limit");
  }
  const auto                                        close_state = [](lua_State* value) { lua_close(value); };
  std::unique_ptr<lua_State, decltype(close_state)> owner(state, close_state);
  evaluation_state                                  execution{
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
  };
  sandbox::control control{.remaining_instructions_ = limits.instructions_, .memory_limit_ = limits.memory_bytes_};
  sandbox::attach(state, control);
  lua_sethook(state, sandbox::instruction_hook, LUA_MASKCOUNT, static_cast<int>(hook_granularity));

  // `lua-5.5-v5` opens its standard-library subset and `json` (ADR-0007) before the `workflow` table is set, so
  // nothing the libraries do can touch it. Opening allocates, so it runs protected against the memory limit.
  if (api == host_api::durable_v5) {
    lua_pushcfunction(state, sandbox::open_v5);
    if (lua_pcall(state, 0, 0, 0) != LUA_OK) {
      return failure_result("lua_memory_limit");
    }
  }

  lua_createtable(state, 0,
                  api == host_api::completion_v0                               ? 1
                  : api == host_api::durable_v1                                ? 3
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
    if (api == host_api::durable_v2 || api == host_api::durable_v3 || api == host_api::durable_v4 ||
        api == host_api::durable_v5) {
      lua_pushlightuserdata(state, std::addressof(execution));
      lua_pushcclosure(state, run_interaction, 1);
      lua_setfield(state, -2, "interact");
    }
    // Registered only for `durable_v4`. An older definition therefore finds `workflow.hold` nil and
    // calling it is an ordinary "attempt to call a nil value" runtime error -- the surface it was
    // admitted with, rather than a capability it silently gained because a newer one exists.
    if (api == host_api::durable_v4 || api == host_api::durable_v5) {
      lua_pushlightuserdata(state, std::addressof(execution));
      lua_pushcclosure(state, hold_liveness, 1);
      lua_setfield(state, -2, "hold");
      lua_pushlightuserdata(state, std::addressof(execution));
      lua_pushcclosure(state, release_liveness, 1);
      lua_setfield(state, -2, "release");
    }
  }
  lua_setglobal(state, "workflow");

  const auto load_status =
      luaL_loadbufferx(state, context.definition_.source_.data(), context.definition_.source_.size(), "workflow", "t");
  if (load_status != LUA_OK) {
    return failure_result(load_status == LUA_ERRMEM ? "lua_memory_limit" : "invalid_workflow_source");
  }
  const auto runtime_status = lua_pcall(state, 0, 0, 0);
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
      if (sentinel == std::addressof(contract_refused_sentinel)) {
        return failure_result("contract_refused", std::move(execution.replayed_commands_), std::move(execution.error_json_),
                              std::move(execution.replayed_interactions_), std::move(execution.command_order_),
                              std::move(execution.replayed_liveness_));
      }
    }
    const auto out_of_memory = runtime_status == LUA_ERRMEM || control.unwinding_ == sandbox::unwind::memory;
    return failure_result(out_of_memory ? "lua_memory_limit" : "lua_runtime_error", std::move(execution.replayed_commands_),
                          std::nullopt, std::move(execution.replayed_interactions_), std::move(execution.command_order_));
  }
  if (!execution.result_json_) {
    return failure_result("workflow_incomplete", std::move(execution.replayed_commands_), std::nullopt,
                          std::move(execution.replayed_interactions_), std::move(execution.command_order_),
                          std::move(execution.replayed_liveness_));
  }
  if (!centurion::engine::json::document::parse(*execution.result_json_)) {
    return failure_result("invalid_workflow_result", std::move(execution.replayed_commands_), std::nullopt,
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
  }
  std::unreachable();
}

auto make_evaluator(sandbox_limits limits) -> std::expected<workflow::evaluator, std::string> {
  return make_evaluator(host_api::completion_v0, limits);
}

auto make_evaluator(host_api api, sandbox_limits limits) -> std::expected<workflow::evaluator, std::string> {
  if (api == host_api::durable_v3 || api == host_api::durable_v4 || api == host_api::durable_v5) {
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
  if (api != host_api::durable_v3 && api != host_api::durable_v4 && api != host_api::durable_v5) {
    return std::unexpected("a contract resolver is accepted only for the durable_v3 to durable_v5 host surfaces");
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

} // namespace centurion::engine::lua
