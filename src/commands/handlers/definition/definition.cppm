/// @file
/// @brief The `definition` command family: inspect installed workflow definitions (ADR-0029).
export module centurion.engine.commands.handlers.definition;

import std;
import etcli;
import etcli.run;
import centurion.engine.commands.context;
import centurion.engine.commands.tree;

namespace centurion::engine::commands::handlers {

/// The values of `definition modules`.
struct definition_modules_arguments {
  std::string                definition_; ///< The definition id.
  std::optional<std::string> source_;     ///< `--source`: the module whose stored source to print.
};

/// Runs `definition modules`.
/// @param invocation The context.
/// @param arguments The command's values.
/// @return The command's exit code.
auto definition_modules(context& invocation, definition_modules_arguments const& arguments) -> exit_code;

/// The `definition` command and its subcommands, for a consumer's root.
/// @return The subtree.
export [[nodiscard]] consteval auto definition_family() -> subtree {
  return declare::cmd(
      {.name_        = "definition",
       .summary_     = "inspect installed workflow definitions",
       .subcommands_ = declare::subcommands(declare::cmd(
           {.name_        = "modules",
            .summary_     = "list a definition's frozen Lua modules, or print one's source",
            .options_     = declare::options(declare::opt({.long_name_   = "--source",
                                                           .description_ = "print this module's stored source",
                                                           .value_       = etcli::value_kind::text,
                                                           .validator_   = non_empty})),
            .positionals_ = declare::positionals(declare::pos({.name_ = "definition", .description_ = "definition id"}))}))});
}

/// The handlers of the `definition` commands, bound to @p host, for `handlers_of`. The consumer's tree must declare
/// `definition_family()` under its root.
/// @param host The session.
/// @return The entries.
export [[nodiscard]] inline auto definition_entries(session& host) {
  return std::tuple{etcli::on<"definition">(group(host, "definition")),
                    etcli::on<"definition modules">(handle(host, &definition_modules, [](auto const& call) {
                      return definition_modules_arguments{.definition_ = text_of(field<"definition">(call)),
                                                          .source_     = optional_text(field<"--source">(call))};
                    }))};
}

} // namespace centurion::engine::commands::handlers
