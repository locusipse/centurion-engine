// Must not compile: a documented exit status has no description.
import std;
import etcli;
import etcli.generate;

constexpr auto tree = etcli::cmd({
    .name_        = "tool",
    .summary_     = "Documentation fixture",
    .subcommands_ = etcli::subcommands(etcli::cmd({.name_ = "copy", .summary_ = "Copy files"})),
});

// Exit status 3 is documented with no description.
inline constexpr auto table = etcli::docs<tree>(
    etcli::document<"copy">({.exit_codes_ = etcli::exit_statuses(etcli::exit_status({.code_ = 3}))}));
auto main() -> int {
  return 0;
}
