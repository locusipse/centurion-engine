/// @file
/// @brief The engine's command families, for any binary built on etcli.
///
/// `centurion-workflow` is one binary built from these families; a consumer builds its own over its own runtime
/// options, so the commands serve its activities. Each family is a compile-time subtree (`db_family()`, `bundle_family()`,
/// `script_family()`, `definition_family()`, `run_family()`, `interaction_family()`, `serve_family()`) that the consumer
/// places under its own root next to the global options (`global_options<defaults>()`) and commands of its own, and a
/// function that returns the family's handlers bound to a `session` (`db_entries(session&)`, ...). `handlers_of<tree>`
/// builds the handler table from the entries; `etcli::run` runs it with `session::run_options()`. A family function also
/// takes subcommands of the consumer's own, which it places in the family's group after the engine's
/// (`run_family(declare::cmd(...))`); their handler entries are the consumer's, composed in the same table. The
/// commands, their options, exit codes and `--json` output are documented once, in docs/cli.md.
export module centurion.engine.commands;

export import centurion.engine.commands.context;
export import centurion.engine.commands.tree;
export import centurion.engine.commands.handlers.bundle;
export import centurion.engine.commands.handlers.pool;
export import centurion.engine.commands.handlers.db;
export import centurion.engine.commands.handlers.definition;
export import centurion.engine.commands.handlers.interaction;
export import centurion.engine.commands.handlers.run;
export import centurion.engine.commands.handlers.script;
export import centurion.engine.commands.handlers.serve;

import std;

namespace centurion::engine::commands {

// Each family's subtree function (a template over the consumer's capacity profile) and its entries function, re-exported
// from the handler modules into this namespace, where a consumer names them.
export using handlers::db_family;
export using handlers::db_entries;
export using handlers::bundle_family;
export using handlers::bundle_entries;
export using handlers::script_family;
export using handlers::script_entries;
export using handlers::definition_family;
export using handlers::definition_entries;
export using handlers::run_family;
export using handlers::run_entries;
export using handlers::interaction_family;
export using handlers::interaction_entries;
export using handlers::serve_family;
export using handlers::serve_entries;
export using handlers::pool_family;
export using handlers::pool_entries;

/// The handlers of every family, bound to @p host, for `handlers_of`. A consumer whose tree declares all seven families
/// passes this and its own entries; one that declares some passes those families' `*_entries` instead.
/// @param host The session.
/// @return The entries, as one tuple.
export [[nodiscard]] inline auto engine_entries(session& host) {
  return std::tuple_cat(handlers::db_entries(host), handlers::bundle_entries(host), handlers::script_entries(host),
                        handlers::definition_entries(host), handlers::run_entries(host), handlers::interaction_entries(host),
                        handlers::serve_entries(host));
}

} // namespace centurion::engine::commands
