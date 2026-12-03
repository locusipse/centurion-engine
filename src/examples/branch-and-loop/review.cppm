/// @file
/// @brief The `branch-and-loop` example's activities: a drafter and a reviewer for `review.lua`.
module;

export module centurion.engine.example.branch_and_loop.review;

import std;
import centurion.engine.example.support;

namespace centurion::engine::example::branch_and_loop {

/// The two activities `review.lua` calls. `example.draft@1` takes `{"topic", "round", "notes"?}` and returns
/// `{"text"}`. `example.review@1` takes `{"text", "round", "approve_at"}` and approves when the round has
/// reached `approve_at`; otherwise it returns notes for the next draft. Both are pure.
/// @return The activities.
export [[nodiscard]] auto activities() -> std::vector<support::function_activity>;

/// Where `review.lua` is.
/// @return The path, in the example's source directory.
export [[nodiscard]] auto workflow_file() -> std::filesystem::path;

} // namespace centurion::engine::example::branch_and_loop
