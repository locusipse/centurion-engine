/// @file
/// @brief Capabilities (ADR-0030): the only code that touches the world, implemented by the host and reached only
/// from an activity, and the grant a run must hold to call one.
export module centurion.engine.capability;

import std;
import centurion.engine.async;
import centurion.engine.json;
import centurion.engine.store;

namespace centurion::engine::capability {

/// What a retried activity does with a finished call that has no per-call option (ADR-0031 §3).
export enum class call_default : std::uint8_t {
  run_again, ///< A retry calls it again.
  once,      ///< A retry returns the finished call's recorded output.
};

/// What a capability is: its name, the contract of its input, output and limits, and who implements it.
export struct capability_descriptor {
  std::string   name_;                             ///< `[a-z0-9_.]{1,64}`, such as `process.exec`.
  std::uint32_t version_{1};                       ///< The contract of its input and output; greater than zero.
  std::string   input_schema_digest_;              ///< Digest of its input schema.
  std::string   output_schema_digest_;             ///< Digest of its output schema.
  std::string   limits_schema_digest_;             ///< Digest of what a grant may constrain.
  call_default  default_{call_default::run_again}; ///< The retry default for its calls.
  /// Which implementation answers, such as `real` or `replay`. A substitute names itself, so a dry run's record never
  /// passes for a real one (ADR-0030 §3).
  std::string implementation_{"real"};
};

/// Where a call comes from. It carries no store handle: a capability doesn't write to the engine.
export struct capability_context {
  std::string                                          run_id_;       ///< The run whose grant allows the call.
  std::string                                          activity_id_;  ///< The activity making it.
  std::string                                          attempt_id_;   ///< The attempt making it.
  std::uint64_t                                        position_{};   ///< The call's place within the attempt, from 0.
  std::stop_token                                      cancellation_; ///< Set when the attempt should stop.
  std::optional<std::chrono::steady_clock::time_point> deadline_{};   ///< When the call must be done, if bounded.
};

/// A finished call: what the caller receives, and what the record keeps.
export struct capability_result {
  json::document value_;    ///< What the activity receives.
  json::document recorded_; ///< What the effect log stores: `value_` with anything secret redacted (ADR-0032 §3).
};

/// A failed call, as a value (ADR-0020's shape).
export struct capability_failure {
  std::string code_;        ///< Such as `capability_not_granted`, `timeout` or a capability's own code.
  std::string message_;     ///< For people.
  bool        retryable_{}; ///< Whether calling again may succeed.
};

/// The outcome of one call.
export using call_outcome = std::expected<capability_result, capability_failure>;

/// A native capability the host implements and registers by name. The engine ships none (ADR-0030 §4).
export class capability {
public:
  /// Capabilities are polymorphic.
  virtual ~capability() = default;

  /// Returns what this capability is. The same object for the capability's whole life.
  /// @return The descriptor.
  [[nodiscard]] virtual auto descriptor() const -> capability_descriptor const& = 0;

  /// Makes one call. The capability enforces @p limits, which only it understands, and reads any secret it needs from
  /// the host's own configuration, never from @p input.
  /// @param context Where the call comes from.
  /// @param input The call's input; the caller keeps its document alive until the call finishes.
  /// @param limits The run's grant's limits, a JSON object; kept alive by the caller likewise.
  /// @return The result and its record form, or a failure.
  virtual auto call(capability_context context, json::value input, json::value limits) -> async::task<call_outcome> = 0;
};

/// Whether @p name can name a capability: 1 to 64 characters of `a-z`, `0-9`, `_` and `.`.
/// @param name The name.
/// @return `true` when valid.
export [[nodiscard]] auto valid_name(std::string_view name) -> bool;

/// The capabilities a runtime serves, by name. Filled while the runtime opens, then only read.
export class registry {
  std::map<std::string, std::shared_ptr<capability>, std::less<>> _by_name;

public:
  /// Registers @p implementation under its descriptor's name.
  /// @param implementation The capability.
  /// @return Success, or why it was refused: a null pointer, an invalid name or version, or a name taken.
  auto add(std::shared_ptr<capability> implementation) -> std::expected<void, std::string>;

  /// Finds the capability registered under @p name.
  /// @param name The name.
  /// @return The capability, or null when none is registered.
  [[nodiscard]] auto find(std::string_view name) const -> std::shared_ptr<capability>;

  /// Lists the registered names.
  /// @return The names, sorted.
  [[nodiscard]] auto names() const -> std::vector<std::string>;
};

/// Calls capability @p name for a run that holds @p grants (ADR-0030 §2). Without a grant for @p name the call fails
/// with `capability_not_granted` and the capability is never invoked; with no capability registered under @p name it
/// fails with `capability_unavailable`. Both are not retryable.
/// @param capabilities The runtime's registry; outlives the call.
/// @param grants The run's grants; outlive the call.
/// @param name The capability to call.
/// @param context Where the call comes from.
/// @param input The call's input; its document outlives the call.
/// @return The capability's outcome, or the refusal.
export auto call(registry const& capabilities, std::span<const store::capability_grant> grants, std::string name,
                 capability_context context, json::value input) -> async::task<call_outcome>;

/// A UTC clock for the effect log's timings.
export using clock_source = std::function<store::timestamp()>;

/// Where one attempt's calls come from, and what the run may use: everything `attempt_calls` needs but the stores.
export struct attempt_scope {
  std::string                                          run_id_;       ///< The run.
  std::string                                          activity_id_;  ///< The activity.
  std::string                                          attempt_id_;   ///< The attempt.
  std::vector<store::capability_grant>                 grants_;       ///< The run's grants.
  std::stop_token                                      cancellation_; ///< Set when the attempt should stop.
  std::optional<std::chrono::steady_clock::time_point> deadline_{};   ///< When the attempt must be done, if bounded.
  /// The executor the store is used from. The effect log's reads and writes hop onto it, so they never interleave with
  /// the scheduler's transactions on the shared connection; the capability itself runs back on the caller's executor.
  /// Null uses the store from the calling thread, for hosts that use it from one thread only.
  async::executor* store_executor_{};
};

/// One attempt's capability calls, each recorded in the effect log around the call (ADR-0032 §1). Calls are numbered
/// from 0 in the order they are made. A call is written `started` before the capability is called and settled after;
/// if the start can't be written, the capability isn't called. A call refused before it reaches a capability (no grant,
/// nothing registered, a bad grant) is not recorded and takes no position. Not thread-safe: one attempt calls from one
/// coroutine at a time.
export class attempt_calls {
  registry const*           _capabilities;
  store::effect_repository* _effects;
  attempt_scope             _scope;
  clock_source              _clock;
  std::uint64_t             _next_position{};

public:
  /// Prepares an attempt's calls.
  /// @param capabilities The runtime's registry; outlives this object.
  /// @param effects The effect log; outlives this object.
  /// @param scope The attempt, and the run's grants.
  /// @param clock The effect log's clock.
  attempt_calls(registry const& capabilities, store::effect_repository& effects, attempt_scope scope, clock_source clock);

  /// Calls capability @p name for the attempt, and records the call.
  /// @param name The capability.
  /// @param input The input; its document outlives the call.
  /// @return The capability's outcome; a refusal; or `effect_log_unavailable`, retryable, when the log can't be written
  /// before the call (the capability is then not called).
  auto call(std::string name, json::value input) -> async::task<call_outcome>;

  /// Returns the position the next recorded call will take.
  /// @return The count of calls recorded so far by this attempt.
  [[nodiscard]] auto next_position() const noexcept -> std::uint64_t;

  /// Returns the attempt this object calls for.
  /// @return The scope.
  [[nodiscard]] auto scope() const noexcept -> attempt_scope const&;
};

/// Writes a failure as the effect log and activities store it.
/// @param failure The failure.
/// @return `{"code": …, "message": …, "retryable": …}`.
export [[nodiscard]] auto failure_json(capability_failure const& failure) -> std::string;

} // namespace centurion::engine::capability
