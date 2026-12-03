/// @file
/// @brief The `human-approval` example: a run that waits for a person's answer, given by another caller.
module;

export module centurion.engine.example.human_approval.approval;

import std;
import centurion.engine.async;
import centurion.engine.runtime;
import centurion.engine.store;

namespace centurion::engine::example::human_approval {

/// Opens a runtime over @p database that serves `example.build@1` and `example.deploy@1`.
/// @param database The engine's database file.
/// @param on The executor the activities run on; it must outlive the runtime.
/// @return The runtime, or its error.
export [[nodiscard]] auto open_host(std::filesystem::path const& database, async::executor& on)
    -> std::expected<runtime::runtime, runtime::error>;

/// Starts `deploy.lua` for @p version as `local`. Call it before the host's scheduler starts.
/// @param host The runtime from `open_host`.
/// @param version The version to build.
/// @return The run, or the error.
export [[nodiscard]] auto start_deploy(runtime::runtime& host, std::string_view version)
    -> std::expected<store::workflow_run, runtime::error>;

/// The approver: another caller with its own runtime on the same database. It waits for the run's pending
/// question, prints it, and answers it.
/// @param database The engine's database file.
/// @param run_id The run to answer for.
/// @param answer `approve`, or anything else to reject.
/// @param timeout How long to wait for the question to appear.
/// @return The question's prompt, or the error.
export [[nodiscard]] auto answer_question(std::filesystem::path const& database, std::string_view run_id, std::string_view answer,
                                          std::chrono::milliseconds timeout) -> std::expected<std::string, runtime::error>;

} // namespace centurion::engine::example::human_approval
