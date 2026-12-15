/// @file
/// @brief The `serve` command family: recover, then run workflows until interrupted.
export module centurion.engine.commands.handlers.serve;

import std;
import etcli;
import etcli.run;
import centurion.engine.commands.context;
import centurion.engine.commands.tree;

namespace centurion::engine::commands::handlers {

/// The values of `serve`.
struct serve_arguments {
  std::optional<std::string>               socket_;            ///< `--socket`.
  std::uint64_t                            max_frame_bytes_{}; ///< `--max-frame-bytes`.
  std::optional<std::string>               remote_contracts_;  ///< `--remote-contracts`.
  std::optional<std::chrono::milliseconds> idle_exit_;         ///< `--idle-exit`, when given.
};

/// The values of `serve stop`.
struct serve_stop_arguments {
  std::uint64_t timeout_{}; ///< `--timeout`, in seconds.
};

/// Runs `serve`.
/// @param invocation The context.
/// @param arguments The command's values.
/// @return The command's exit code.
auto serve(context& invocation, serve_arguments const& arguments) -> exit_code;
/// Runs `serve status`.
/// @param invocation The context.
/// @return The command's exit code.
auto serve_status(context& invocation) -> exit_code;
/// Runs `serve stop`.
/// @param invocation The context.
/// @param arguments The command's values.
/// @return The command's exit code.
auto serve_stop(context& invocation, serve_stop_arguments const& arguments) -> exit_code;

/// The `serve` command, with `serve status` and `serve stop`, for a consumer's root. A consumer whose daemon is
/// another program may leave it out, or declare it again under a name of its own.
/// @tparam Caps The capacity profile of the consumer's tree (`tree_capacities` by default).
/// @tparam Extra The consumer's own subcommands of the group: each an `etcli::command_tree<Caps>`, such as
///         `declare_for<Caps>::cmd(...)` (ADR-0038).
/// @param extra Placed in the group after the engine's own commands, in the order given. A name the group already
///        has makes the tree invalid (`etcli::valid`), which stops the build.
/// @return The subtree: with no extra commands, exactly the engine's own.
export template <etcli::capacities Caps = tree_capacities, std::same_as<etcli::command_tree<Caps>>... Extra>
[[nodiscard]] consteval auto serve_family(Extra... extra) -> etcli::command_tree<Caps> {
  using profile = etcli::declaration_profile<Caps>;
  return profile::cmd(
      {.name_    = "serve",
       .summary_ = "run workflows and serve the socket until interrupted or idle (--idle-exit)",
       .options_ = profile::options(profile::opt({.long_name_   = "--socket",
                                                  .description_ = "socket path (default: <database>.sock)",
                                                  .value_       = etcli::value_kind::path,
                                                  .validator_   = non_empty}),
                                    profile::opt({.long_name_     = "--max-frame-bytes",
                                                  .description_   = "largest protocol frame, at most 64 MiB",
                                                  .value_         = etcli::value_kind::unsigned_integer,
                                                  .default_value_ = "8388608"}),
                                    profile::opt({.long_name_   = "--remote-contracts",
                                                  .description_ = "JSON file of activity contracts remote workers may serve",
                                                  .value_       = etcli::value_kind::path,
                                                  .validator_   = non_empty}),
                                    profile::opt({.long_name_   = "--idle-exit",
                                                  .description_ = "retire once idle for this long, such as 0, 500ms, 60s or 5m",
                                                  .value_       = etcli::value_kind::duration})),
       .subcommands_ = profile::subcommands(
           profile::cmd(
               {.name_ = "status", .summary_ = "show the daemon serving the database: its mode, why it is up, its holds"}),
           profile::cmd({.name_    = "stop",
                         .summary_ = "stop the daemon serving the database, and wait for it to exit",
                         .options_ = profile::options(profile::opt({.long_name_     = "--timeout",
                                                                    .description_   = "seconds to wait for it to exit",
                                                                    .value_         = etcli::value_kind::unsigned_integer,
                                                                    .default_value_ = "30"}))}),
           extra...)});
}

/// The handlers of the `serve` commands, bound to @p host, for `handlers_of`. The consumer's tree must declare
/// `serve_family()` under its root.
/// @param host The session.
/// @return The entries.
export [[nodiscard]] inline auto serve_entries(session& host) {
  return std::tuple{
      etcli::on<"serve">(handle(host, &serve,
                                [](auto const& call) {
                                  return serve_arguments{
                                      .socket_           = optional_text(field<"--socket">(call)),
                                      .max_frame_bytes_  = field<"--max-frame-bytes">(call),
                                      .remote_contracts_ = optional_text(field<"--remote-contracts">(call)),
                                      .idle_exit_ = given<"--idle-exit">(call)
                                                        ? std::optional{std::chrono::duration_cast<std::chrono::milliseconds>(
                                                              field<"--idle-exit">(call))}
                                                        : std::nullopt};
                                })),
      etcli::on<"serve status">(handle(host, &serve_status)),
      etcli::on<"serve stop">(
          handle(host, &serve_stop, [](auto const& call) { return serve_stop_arguments{field<"--timeout">(call)}; })),
  };
}

} // namespace centurion::engine::commands::handlers
