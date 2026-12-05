/// @file
/// @brief The `compensation` example's activities over an in-memory inventory, for `book.lua`.
module;

export module centurion.engine.example.compensation.booking;

import std;
import centurion.engine.example.support;

namespace centurion::engine::example::compensation {

/// The holds currently taken, shared by the activities. Thread-safe: attempts run on the executor.
export class inventory {
  mutable std::mutex    _mutex;
  std::set<std::string> _holds;

public:
  /// Takes a hold on an item. Taking the same hold again is harmless.
  /// @param hold The hold's name.
  auto take(std::string hold) -> void;
  /// Gives a hold back. Giving back one that isn't held is harmless.
  /// @param hold The hold's name.
  auto release(std::string const& hold) -> void;
  /// Returns the holds currently taken.
  /// @return The holds, in name order.
  [[nodiscard]] auto holds() const -> std::vector<std::string>;
};

/// The three activities `book.lua` calls, over @p stock:
/// - `example.hold@1` takes `{"item"}`, holds `hold-<item>` and returns `{"hold"}` (idempotent);
/// - `example.charge@1` takes `{"amount", "card"}`: `"declined"` returns `{"ok": false, "reason"}`,
///   `"broken"` fails the activity with `payment_unavailable`, anything else returns `{"ok": true}`;
/// - `example.release@1` takes `{"hold"}` and gives it back (idempotent).
/// @param stock The inventory; it must outlive the registry.
/// @return The activities.
export [[nodiscard]] auto activities(std::shared_ptr<inventory> stock) -> std::vector<support::function_activity>;

/// Where `book.lua` is.
/// @return The path, in the example's source directory.
export [[nodiscard]] auto workflow_file() -> std::filesystem::path;

/// Where `book_v7.lua` is: the same booking on `lua-5.5-v7`, which compensates a failed payment too (ADR-0020).
/// @return The path, in the example's source directory.
export [[nodiscard]] auto workflow_file_v7() -> std::filesystem::path;

} // namespace centurion::engine::example::compensation
