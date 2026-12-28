/// @file
/// @brief The `pool` command family: show who holds and who waits for the slots of each pool.
export module centurion.engine.commands.handlers.pool;

import std;
import etcli;
import etcli.run;
import centurion.engine.commands.context;
import centurion.engine.commands.tree;

namespace centurion::engine::commands::handlers {

/// Runs `pool list`.
/// @param invocation The context.
/// @return The command's exit code.
auto pool_list(context& invocation) -> exit_code;

/// The `pool` command and its subcommands, for a consumer's root. It is not among the families of `engine_entries`,
/// so a consumer adds it where it wants it.
/// @tparam Caps The capacity profile of the consumer's tree (`tree_capacities` by default).
/// @tparam Extra The consumer's own subcommands of the group.
/// @param extra Placed in the group after the engine's own commands, in the order given.
/// @return The subtree: with no extra commands, exactly the engine's own.
export template <etcli::capacities Caps = tree_capacities, std::same_as<etcli::command_tree<Caps>>... Extra>
[[nodiscard]] consteval auto pool_family(Extra... extra) -> etcli::command_tree<Caps> {
  using profile = etcli::declaration_profile<Caps>;
  return profile::cmd(
      {.name_        = "pool",
       .summary_     = "see the pools of slots",
       .subcommands_ = profile::subcommands(
           profile::cmd({.name_ = "list", .summary_ = "show each pool, who holds its slots and who waits"}), extra...)});
}

/// The handlers of the `pool` commands, bound to @p host, for `handlers_of`. The consumer's tree must declare
/// `pool_family()` under its root.
/// @param host The session.
/// @return The entries.
export [[nodiscard]] inline auto pool_entries(session& host) {
  return std::tuple{
      etcli::on<"pool">(group(host, "pool")),
      etcli::on<"pool list">(handle(host, &pool_list)),
  };
}

} // namespace centurion::engine::commands::handlers
