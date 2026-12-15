// Must not compile: an exit status is documented twice for one command.
import std;
import etcli;
import etcli.generate;

constexpr auto tree = etcli::cmd({
    .name_        = "tool",
    .summary_     = "Documentation fixture",
    .subcommands_ = etcli::subcommands(etcli::cmd({.name_ = "copy", .summary_ = "Copy files"})),
});

// Exit status 1 is documented twice.
inline constexpr auto table = etcli::docs<tree>(
    etcli::document<"copy">({.exit_codes_ = etcli::exit_statuses(etcli::exit_status({.code_ = 1, .description_ = "Failed."}),
                                                                 etcli::exit_status({.code_ = 1, .description_ = "Broken."}))}));
auto main() -> int {
  return 0;
}
