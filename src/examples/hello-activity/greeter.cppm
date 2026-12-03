/// @file
/// @brief The `hello-activity` example: one consumer activity, and a function that runs a bundle that calls it.
///
/// This is the smallest useful consumer of the engine. It registers an activity (`example.greet@1`) with an
/// extension registry, opens a runtime over a SQLite file with that registry, installs a Lua bundle from a
/// directory, starts a run of it, and drives the run until it settles. `main.cpp` wraps it in a command line,
/// and `greeter.t.cpp` runs it end to end. See `src/examples/README.md`.
module;

export module centurion.engine.example.hello_activity.greeter;

import std;
import centurion.engine.async;
import centurion.engine.extension;
import centurion.engine.runtime;
import centurion.engine.store;

namespace centurion::engine::example::hello_activity {

/// The activity's qualified name, as a workflow calls it: `namespace.name@contract_version`.
export inline constexpr std::string_view greet_activity = "example.greet@1";

/// Builds the extension registry that serves `example.greet@1`. It takes `{"name": "<text>"}` and returns
/// `{"text": "Hello, <name>!"}`; an input without a non-empty `name` fails the activity with
/// `invalid_input`, which fails the run.
/// @param on The executor the activity's attempts run on. It must outlive every runtime given the registry.
/// @return The registry, or the registration's error.
export [[nodiscard]] auto make_extensions(async::executor& on)
    -> std::expected<std::shared_ptr<extension::registry>, extension::error>;

/// What `greet` needs: where the database is, where the bundles are, and who to greet.
export struct greeting_request {
  std::filesystem::path     database_{};                        ///< SQLite file, or `:memory:`.
  std::filesystem::path     bundles_{};                         ///< A directory of bundle directories.
  std::string               name_{};                            ///< Who to greet: the run's input.
  std::chrono::milliseconds timeout_{std::chrono::seconds{30}}; ///< The longest wait for the run to settle.
};

/// Opens the runtime, recovers any interrupted work, installs the bundles, starts a run of the `greet`
/// bundle, and runs the engine until that run settles. Installing is idempotent, so calling it again
/// over the same database reuses the installed bundle.
/// @param request The database, bundles and name.
/// @return The settled run: `completed` with its result JSON, or `failed` with its error JSON. A run that
///         didn't settle within the timeout is a `timeout` error; anything else the runtime refuses is
///         its own error.
export [[nodiscard]] auto greet(greeting_request const& request) -> std::expected<store::workflow_run, runtime::error>;

} // namespace centurion::engine::example::hello_activity
