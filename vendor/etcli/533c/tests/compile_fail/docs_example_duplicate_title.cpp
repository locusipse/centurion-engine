// Must not compile: two documentation examples share a title.
import std;
import etcli;
import etcli.generate;

constexpr auto tree = etcli::cmd({
    .name_        = "tool",
    .summary_     = "Documentation fixture",
    .subcommands_ = etcli::subcommands(etcli::cmd({.name_ = "copy", .summary_ = "Copy files"})),
});

// Two examples called "Copy".
inline constexpr auto table = etcli::docs<tree>(etcli::document<"copy">(
    {.examples_ = etcli::examples(etcli::example({.title_ = "Copy", .command_ = "tool copy a b"}),
                                  etcli::example({.title_ = "Copy", .command_ = "tool copy c d"}))}));
auto main() -> int {
  return 0;
}
