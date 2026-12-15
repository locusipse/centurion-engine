/// @file
/// @brief The `bundle` command family: install, list, publish and retire workflow bundles.
export module centurion.engine.commands.handlers.bundle;

import std;
import etcli;
import etcli.run;
import centurion.engine.commands.context;
import centurion.engine.commands.tree;

namespace centurion::engine::commands::handlers {

/// The values of `bundle install`.
struct bundle_install_arguments {
  std::string path_; ///< The bundle directory, or a directory of them.
};

/// The values of `bundle publish` and `bundle retire`.
struct bundle_selector_arguments {
  std::string bundle_; ///< `name@version`.
};

/// Runs `bundle install`.
/// @param invocation The context.
/// @param arguments The command's values.
/// @return The command's exit code.
auto bundle_install(context& invocation, bundle_install_arguments const& arguments) -> exit_code;
/// Runs `bundle list`.
/// @param invocation The context.
/// @return The command's exit code.
auto bundle_list(context& invocation) -> exit_code;
/// Runs `bundle publish`.
/// @param invocation The context.
/// @param arguments The command's values.
/// @return The command's exit code.
auto bundle_publish(context& invocation, bundle_selector_arguments const& arguments) -> exit_code;
/// Runs `bundle retire`.
/// @param invocation The context.
/// @param arguments The command's values.
/// @return The command's exit code.
auto bundle_retire(context& invocation, bundle_selector_arguments const& arguments) -> exit_code;

/// The `bundle` command and its subcommands, for a consumer's root.
/// @tparam Caps The capacity profile of the consumer's tree (`tree_capacities` by default).
/// @return The subtree.
export template <etcli::capacities Caps = tree_capacities>
[[nodiscard]] consteval auto bundle_family() -> etcli::command_tree<Caps> {
  using profile = etcli::declaration_profile<Caps>;
  return profile::cmd(
      {.name_        = "bundle",
       .summary_     = "install and manage workflow bundles",
       .subcommands_ = profile::subcommands(
           profile::cmd(
               {.name_        = "install",
                .summary_     = "install and publish a bundle directory, or a directory of them",
                .positionals_ = profile::positionals(profile::pos({.name_ = "path", .description_ = "bundle directory"}))}),
           profile::cmd({.name_ = "list", .summary_ = "list the bundles the principal may start"}),
           profile::cmd(
               {.name_        = "publish",
                .summary_     = "make a version the one new starts select",
                .positionals_ = profile::positionals(profile::pos({.name_ = "bundle", .description_ = "name@version"}))}),
           profile::cmd(
               {.name_        = "retire",
                .summary_     = "stop admitting runs of a version",
                .positionals_ = profile::positionals(profile::pos({.name_ = "bundle", .description_ = "name@version"}))}))});
}

/// The handlers of the `bundle` commands, bound to @p host, for `handlers_of`. The consumer's tree must declare
/// `bundle_family()` under its root.
/// @param host The session.
/// @return The entries.
export [[nodiscard]] inline auto bundle_entries(session& host) {
  return std::tuple{
      etcli::on<"bundle">(group(host, "bundle")),
      etcli::on<"bundle install">(
          handle(host, &bundle_install, [](auto const& call) { return bundle_install_arguments{text_of(field<"path">(call))}; })),
      etcli::on<"bundle list">(handle(host, &bundle_list)),
      etcli::on<"bundle publish">(handle(
          host, &bundle_publish, [](auto const& call) { return bundle_selector_arguments{text_of(field<"bundle">(call))}; })),
      etcli::on<"bundle retire">(handle(
          host, &bundle_retire, [](auto const& call) { return bundle_selector_arguments{text_of(field<"bundle">(call))}; })),
  };
}

} // namespace centurion::engine::commands::handlers
