/// @file
/// @brief The engine's command families, for any binary built on `centurion.engine.cli` (ADR-0025).
///
/// `centurion-workflow` is one binary built from these families; a consumer builds its own over its own runtime
/// options, so the commands serve its activities. A consumer declares the global options with its own defaults
/// (`add_globals`), adds the families it wants (`add_commands`), and may add its own commands beside them. The
/// commands, their options, exit codes and `--json` output are documented once, in docs/cli.md.
export module centurion.engine.commands;

export import centurion.engine.commands.context;

import std;
import centurion.engine.cli;
import centurion.engine.runtime;

namespace centurion::engine::commands {

/// One command family.
export enum class family : std::uint8_t {
  db,          ///< `db migrate`, `db status`.
  bundle,      ///< `bundle install`, `list`, `publish`, `retire`.
  script,      ///< `script check`, `script run`.
  definition,  ///< `definition modules` (ADR-0029).
  run,         ///< `run start`, `list`, `show`, `history`, `pause`, `resume`, `cancel`, `replay`, `export`.
  interaction, ///< `interaction list`, `interaction answer`.
  serve,       ///< `serve`, `serve status`, `serve stop`.
};

/// Every family, in the order help lists them.
export inline constexpr std::array<family, 7> all_families{family::db,  family::bundle,      family::script, family::definition,
                                                           family::run, family::interaction, family::serve};

/// Adds @p families to @p application, each command opening its runtime from @p base with the global options
/// applied. Declare the global options first, with `add_globals`. A daemon started on demand runs this binary's own
/// `serve` with the engine's 60-second cooldown; the overload with `global_defaults` names another.
/// @param application The application.
/// @param base The runtime composition every invocation starts from, including the binary's extensions.
/// @param families The families to add, in help order.
/// @return Success, or the first registration failure (such as a command path the binary already declared).
export auto add_commands(cli::application& application, runtime::runtime_options const& base,
                         std::span<family const> families = all_families) -> std::expected<void, std::string>;

/// Adds @p families to @p application as the other overload does, with the binary's @p defaults in every invocation's
/// context: the daemon command `--daemon auto` starts, its cooldown, and the server name `serve` reports and `auto`
/// requires (ADR-0026). Pass the same defaults as to `add_globals`.
/// @param application The application.
/// @param base The runtime composition every invocation starts from, including the binary's extensions.
/// @param defaults The binary's defaults.
/// @param families The families to add, in help order.
/// @return Success, or the first registration failure (such as a command path the binary already declared).
export auto add_commands(cli::application& application, runtime::runtime_options const& base, global_defaults const& defaults,
                         std::span<family const> families = all_families) -> std::expected<void, std::string>;

} // namespace centurion::engine::commands
