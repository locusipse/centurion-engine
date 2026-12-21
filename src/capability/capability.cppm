/// @file
/// @brief Capabilities: the only code that touches the world, implemented by the host and reached only
/// from an activity, and the grant a run must hold to call one.
export module centurion.engine.capability;

import std;
import centurion.engine.async;
import centurion.engine.json;
import centurion.engine.store;

namespace centurion::engine::capability {

/// What a retried activity does with a finished call that has no per-call option.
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
  /// passes for a real one.
  std::string implementation_{"real"};
};

/// The frozen definition of the run that makes a call, as stored. A capability may admit a call by it, such as
/// by whether the run's code was installed by an operator or proposed in a script.
export struct caller_definition {
  std::string   definition_id_; ///< The definition-version identifier.
  std::string   name_;          ///< The workflow name.
  std::uint64_t version_{};     ///< The version within the name.
  std::string   source_sha256_; ///< Lowercase hexadecimal digest of the frozen source.
  /// How the definition entered the engine. A context nobody filled reads `generated`, the least trusted origin, so it
  /// never passes for an installed one.
  store::workflow_origin origin_{store::workflow_origin::generated};
};

/// Where a call comes from. It carries no store handle: a capability doesn't write to the engine.
export struct capability_context {
  std::string       run_id_;      ///< The run whose grant allows the call.
  std::string       root_run_id_; ///< The root of the run's tree; a root's own id.
  caller_definition caller_;      ///< The definition the run executes.
  caller_definition granted_by_;  ///< The definition that fixed the run's grants.
  std::string       activity_id_; ///< The activity making it.
  /// The registered type of the activity making it, as its record holds it (`name@version`); empty when nobody filled
  /// it.
  std::string                                          activity_type_;
  std::string                                          attempt_id_;   ///< The attempt making it.
  std::uint64_t                                        position_{};   ///< The call's place within the attempt, from 0.
  std::stop_token                                      cancellation_; ///< Set when the attempt should stop.
  std::optional<std::chrono::steady_clock::time_point> deadline_{};   ///< When the call must be done, if bounded.
};

/// A finished call: what the caller receives, and what the record keeps.
export struct capability_result {
  json::document value_;    ///< What the activity receives.
  json::document recorded_; ///< What the effect log stores: `value_` with anything secret redacted.
};

/// A failed call, as a value, shaped like an activity's failure.
export struct capability_failure {
  std::string code_;        ///< Such as `capability_not_granted`, `timeout` or a capability's own code.
  std::string message_;     ///< For people.
  bool        retryable_{}; ///< Whether calling again may succeed.
  /// Set only with the code `outcome_unclear`: an earlier attempt started this once call and recorded no result.
  /// The capability wasn't called and no position was taken. The caller runs its check, or ends
  /// the attempt as this says: park it, or fail it with `effect_outcome_unknown`.
  std::optional<store::unclear_call> unclear_{};
};

/// The outcome of one call.
export using call_outcome = std::expected<capability_result, capability_failure>;

/// A native capability the host implements and registers by name. The engine ships none.
export class capability {
public:
  /// Capabilities are polymorphic.
  virtual ~capability() = default;

  /// Returns what this capability is. The same object for the capability's whole life.
  /// @return The descriptor.
  [[nodiscard]] virtual auto descriptor() const -> capability_descriptor const& = 0;

  /// Names the implementation that answers a call with @p input, for the effect log, which writes it before the call
  /// runs. A capability that has several implementations behind one name, such as one per backend, answers by its input;
  /// the default is the descriptor's own label. At most 64 bytes, like the label.
  /// @param input The call's input, as it will be passed to `call`.
  /// @return The implementation's name.
  [[nodiscard]] virtual auto implementation_of(json::value input) const -> std::string {
    static_cast<void>(input);
    return descriptor().implementation_;
  }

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

/// Calls capability @p name for a run that holds @p grants. Without a grant for @p name the call fails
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
  std::string                                          run_id_;        ///< The run.
  std::string                                          root_run_id_;   ///< The root of the run's tree.
  caller_definition                                    caller_;        ///< The definition the run executes.
  caller_definition                                    granted_by_;    ///< The definition that fixed the run's grants.
  std::string                                          activity_id_;   ///< The activity.
  std::string                                          activity_type_; ///< The activity's registered type.
  std::string                                          attempt_id_;    ///< The attempt.
  std::vector<store::capability_grant>                 grants_;        ///< The run's grants.
  std::stop_token                                      cancellation_;  ///< Set when the attempt should stop.
  std::optional<std::chrono::steady_clock::time_point> deadline_{};    ///< When the attempt must be done, if bounded.
  /// The executor the store is used from. The effect log's reads and writes hop onto it, so they never interleave with
  /// the scheduler's transactions on the shared connection; the capability itself runs back on the caller's executor.
  /// Null uses the store from the calling thread, for hosts that use it from one thread only.
  async::executor* store_executor_{};
};

/// How one call is retried, chosen by its caller.
export struct call_options {
  /// `once` (`once = true` in Lua) or `run_again` (`again = true`) in place of the capability's default.
  std::optional<call_default> rule_{};
  bool                        fresh_{}; ///< Don't reuse an earlier attempt's finished call: call again.
  /// For an unclear once call, park or fail in place of the run's setting.
  std::optional<store::unclear_call> unclear_{};
  /// The caller's check found that an earlier attempt's unclear call didn't happen: call it.
  bool checked_{};
};

/// Values of finished calls whose record isn't the value, held in memory so a retry in this process can still reuse
/// them: under `metadata` capture, past the ceiling, or when the capability redacted its record. Shared
/// by a runtime's attempts and thread-safe. Bounded: the oldest values go first, and a call whose value is gone runs
/// again, or for a once call is unclear.
export class value_memory {
  mutable std::mutex                            _mutex;
  std::unordered_map<std::int64_t, std::string> _values;
  std::deque<std::int64_t>                      _order;
  std::size_t                                   _bytes{};
  std::size_t                                   _limit;

public:
  /// Prepares an empty memory.
  /// @param limit The most value bytes held at once.
  explicit value_memory(std::size_t limit = std::size_t{64} * 1024U * 1024U);

  /// Keeps the value of a finished call.
  /// @param call_id The call's row in the effect log.
  /// @param value_json The value the activity got.
  auto remember(std::int64_t call_id, std::string value_json) -> void;

  /// Returns a kept value.
  /// @param call_id The call's row.
  /// @return The value, or nothing when it was never kept or has gone.
  [[nodiscard]] auto recall(std::int64_t call_id) const -> std::optional<std::string>;
};

/// One attempt's capability calls, each recorded in the effect log around the call. Calls are numbered
/// from 0 in the order they are made. A call is written `started` before the capability is called and settled after;
/// if the start can't be written, the capability isn't called. A call refused before it reaches a capability (no grant,
/// nothing registered, a bad grant) is not recorded and takes no position. Not thread-safe: one attempt calls from one
/// coroutine at a time.
export class attempt_calls {
  registry const*                                    _capabilities;
  store::effect_repository*                          _effects;
  attempt_scope                                      _scope;
  clock_source                                       _clock;
  value_memory*                                      _memory;
  std::uint64_t                                      _next_position{};
  std::optional<std::vector<store::capability_call>> _earlier;
  std::optional<store::effect_settings>              _settings;

  auto load_earlier() -> async::task<std::optional<capability_failure>>;

public:
  /// Prepares an attempt's calls.
  /// @param capabilities The runtime's registry; outlives this object.
  /// @param effects The effect log; outlives this object.
  /// @param scope The attempt, and the run's grants.
  /// @param clock The effect log's clock.
  /// @param memory Values kept in memory for retries, or none; outlives this object.
  attempt_calls(registry const& capabilities, store::effect_repository& effects, attempt_scope scope, clock_source clock,
                value_memory* memory = nullptr);

  /// Calls capability @p name for the attempt, and records the call, under the retry rules: a call an earlier
  /// attempt of this activity finished at the same position with the same input returns that value, recorded as
  /// `memoized`, unless it is `fresh`; an unfinished one runs again, unless it is a once call, which is unclear.
  /// @param name The capability.
  /// @param input The input; its document outlives the call.
  /// @param options The call's own retry rules.
  /// @return The capability's or the reused outcome; a refusal; `outcome_unclear` with `unclear_` set; or
  /// `effect_log_unavailable`, retryable, when the log can't be written before the call (the capability is then not
  /// called).
  auto call(std::string name, json::value input, call_options options = {}) -> async::task<call_outcome>;

  /// Records that the caller's check found an unclear once call happened, with @p value as its result, without
  /// calling the capability. It takes the call's position, as `call` would have.
  /// @param name The capability.
  /// @param input The call's input.
  /// @param value What the check says the call returned.
  /// @return The value as the call's outcome, or a refusal as `call` gives.
  auto record_checked(std::string name, json::value input, json::value value) -> async::task<call_outcome>;

  /// Returns the run's effect settings, read once per attempt.
  /// @return The settings, or nothing when they can't be read.
  auto settings() -> async::task<std::optional<store::effect_settings>>;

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
