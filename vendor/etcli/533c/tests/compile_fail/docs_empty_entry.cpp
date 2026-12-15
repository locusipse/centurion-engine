// Must not compile: a documentation list has an empty entry.
import std;
import etcli;
import etcli.generate;

constexpr auto tree = etcli::cmd({
    .name_        = "tool",
    .summary_     = "Documentation fixture",
    .subcommands_ = etcli::subcommands(etcli::cmd({.name_ = "copy", .summary_ = "Copy files"})),
});

// A "see also" list with an empty entry.
inline constexpr auto table = etcli::docs<tree>(etcli::document<"copy">({.see_also_ = etcli::lines("tool(1)", "")}));
auto main() -> int {
  return 0;
}
