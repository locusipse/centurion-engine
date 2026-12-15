// Must not compile: a documentation example has an empty command.
import std;
import etcli;
import etcli.generate;

constexpr auto tree = etcli::cmd({
    .name_        = "tool",
    .summary_     = "Documentation fixture",
    .subcommands_ = etcli::subcommands(etcli::cmd({.name_ = "copy", .summary_ = "Copy files"})),
});

// An example with no command line.
inline constexpr auto table = etcli::docs<tree>(
    etcli::document<"copy">({.examples_ = etcli::examples(etcli::example({.title_ = "Copy", .command_ = ""}))}));
auto main() -> int {
  return 0;
}
