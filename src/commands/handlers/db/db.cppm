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
/// @return The subtree.
export template <etcli::capacities Caps = tree_capacities> [[nodiscard]] consteval auto db_family() -> etcli::command_tree<Caps> {
  using profile = etcli::declaration_profile<Caps>;
  return profile::cmd({.name_        = "db",
                       .summary_     = "create and inspect the engine schema",
                       .subcommands_ = profile::subcommands(
                           profile::cmd({.name_ = "migrate", .summary_ = "apply pending engine migrations"}),
                           profile::cmd({.name_ = "status", .summary_ = "list engine migrations and whether each is applied"}))});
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
