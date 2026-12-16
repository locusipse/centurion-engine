/// @file
/// @brief The `db` command family: create and inspect the engine schema.
export module centurion.engine.commands.handlers.db;

import std;
import etcli;
import etcli.run;
import centurion.engine.commands.context;
import centurion.engine.commands.tree;

namespace centurion::engine::commands::handlers {

/// Runs `db migrate`.
/// @param invocation The context.
/// @return The command's exit code.
auto db_migrate(context& invocation) -> exit_code;
/// Runs `db status`.
/// @param invocation The context.
/// @return The command's exit code.
auto db_status(context& invocation) -> exit_code;

/// The `db` command and its subcommands, for a consumer's root.
/// @tparam Caps The capacity profile of the consumer's tree (`tree_capacities` by default).
/// @tparam Extra The consumer's own subcommands of the group: each an `etcli::command_tree<Caps>`, such as
///         `declare_for<Caps>::cmd(...)` (ADR-0038).
/// @param extra Placed in the group after the engine's own commands, in the order given. A name the group already
///        has makes the tree invalid (`etcli::valid`), which stops the build.
/// @return The subtree: with no extra commands, exactly the engine's own.
export template <etcli::capacities Caps = tree_capacities, std::same_as<etcli::command_tree<Caps>>... Extra>
[[nodiscard]] consteval auto db_family(Extra... extra) -> etcli::command_tree<Caps> {
  using profile = etcli::declaration_profile<Caps>;
  return profile::cmd(
      {.name_        = "db",
       .summary_     = "create and inspect the engine schema",
       .subcommands_ = profile::subcommands(
           profile::cmd({.name_ = "migrate", .summary_ = "apply pending engine migrations"}),
           profile::cmd({.name_ = "status", .summary_ = "list engine migrations and whether each is applied"}), extra...)});
}

/// The handlers of the `db` commands, bound to @p host, for `handlers_of`. The consumer's tree must declare
/// `db_family()` under its root.
/// @param host The session.
/// @return The entries.
export [[nodiscard]] inline auto db_entries(session& host) {
  return std::tuple{etcli::on<"db">(group(host, "db")), etcli::on<"db migrate">(handle(host, &db_migrate)),
                    etcli::on<"db status">(handle(host, &db_status))};
}

} // namespace centurion::engine::commands::handlers
