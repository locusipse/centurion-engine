/// @file
/// @brief What the examples share, so each one shows its own idea: activities as plain functions, result
/// helpers, running a Lua script to settlement, and a scratch directory.
///
/// `hello-activity` registers its activity through the raw extension API; the other examples use these
/// helpers, which build the same descriptors and handlers underneath.
module;

export module centurion.engine.example.support;

import std;
import centurion.engine.activity;
import centurion.engine.async;
import centurion.engine.extension;
import centurion.engine.json;
import centurion.engine.runtime;
import centurion.engine.store;

namespace centurion::engine::example::support {

/// A successful activity result.
/// @param result_json The result, a JSON value the workflow receives as a string.
/// @return The result.
export [[nodiscard]] auto succeeded(std::string result_json) -> activity::execution_result;

/// A failed activity result, with `{"code", "message", "retryable": false}` as its error JSON. A failure
/// the workflow doesn't handle becomes the run's error.
/// @param code A stable failure class.
/// @param message What went wrong, for people.
/// @return The result.
export [[nodiscard]] auto failed(std::string code, std::string message) -> activity::execution_result;

/// One activity served by a plain function, run once per attempt on the registry's executor.
export struct function_activity {
  std::string            namespace_{};                          ///< Integration namespace, such as `example`.
  std::string            name_{};                               ///< Name within the namespace.
  store::activity_effect effect_{store::activity_effect::pure}; ///< What a repeat would do.
  std::size_t            max_concurrent_attempts_{4};           ///< Live attempts of this contract at once.
  std::function<activity::execution_result(activity::activity_context const&)> run_{}; ///< The work.
};

/// Registers @p activities, each at contract version 1, and authorizes them with no capabilities.
/// @param activities The activities.
/// @param on The executor their attempts run on; it must outlive every runtime given the registry.
/// @return The registry, or the first registration error.
export [[nodiscard]] auto make_registry(std::vector<function_activity> activities, async::executor& on)
    -> std::expected<std::shared_ptr<extension::registry>, extension::error>;

/// Reads one member of a JSON object.
/// @tparam Value `bool`, `std::int64_t`, `std::uint64_t`, `double` or `std::string`.
/// @param text The JSON object.
/// @param key The member's key.
/// @return The value, or empty when the text isn't an object or the member is missing or another type.
export template <typename Value> [[nodiscard]] auto member(std::string_view text, std::string_view key) -> std::optional<Value> {
  auto const document = json::document::parse(text);
  if (!document) {
    return std::nullopt;
  }
  auto found = document->at_key(key).and_then([](json::value value) { return value.get<Value>(); });
  return found ? std::optional<Value>{std::move(*found)} : std::nullopt;
}

/// Reads a text file whole.
/// @param path The file.
/// @return Its bytes, or a `not_found` error.
export [[nodiscard]] auto read_text(std::filesystem::path const& path) -> std::expected<std::string, runtime::error>;

/// A Lua file to run as a script run.
export struct script_request {
  std::filesystem::path     file_{};                            ///< The script.
  std::string               input_json_{"{}"};                  ///< The run's input.
  std::string               principal_{"local"};                ///< Who starts and owns the run.
  std::chrono::milliseconds timeout_{std::chrono::seconds{30}}; ///< The longest wait for it to settle.
};

/// Starts @p request's script on `lua-5.5-v5` and runs the engine until the run settles.
/// @param host The runtime. If its scheduler isn't running, this starts it and stops it once the run
///             settles, which leaves other runs' activities still in flight to wait out their leases;
///             start the scheduler first when other runs are moving too.
/// @param request The script and its input.
/// @return The settled run, a `timeout` error when it didn't settle, or the start's error.
export [[nodiscard]] auto run_script(runtime::runtime& host, script_request const& request)
    -> std::expected<store::workflow_run, runtime::error>;

/// Runs the engine until @p run_id settles.
/// @param host The runtime. If its scheduler isn't running, this starts it and stops it once the run
///             settles; see `run_script`.
/// @param run_id The run.
/// @param timeout The longest wait.
/// @return The settled run, or a `timeout` error when it didn't settle.
export [[nodiscard]] auto settle(runtime::runtime& host, std::string_view run_id,
                                 std::chrono::milliseconds timeout = std::chrono::seconds{30})
    -> std::expected<store::workflow_run, runtime::error>;

/// A fresh temporary directory, removed with everything in it when this goes out of scope.
export class scratch_directory {
  std::filesystem::path _path;

public:
  /// Creates the directory.
  /// @param prefix The start of its name.
  explicit scratch_directory(std::string_view prefix);
  /// Removes the directory.
  ~scratch_directory();
  scratch_directory(scratch_directory const&)                    = delete;
  auto operator=(scratch_directory const&) -> scratch_directory& = delete;

  /// Returns the directory.
  /// @return Its path.
  [[nodiscard]] auto path() const noexcept -> std::filesystem::path const&;
};

} // namespace centurion::engine::example::support
