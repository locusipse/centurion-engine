// Must not compile: a documentation entry names a command the tree does not have.
import std;
import etcli;
import etcli.generate;

constexpr auto tree = etcli::cmd({
    .name_        = "tool",
    .summary_     = "Documentation fixture",
    .subcommands_ = etcli::subcommands(etcli::cmd({.name_ = "copy", .summary_ = "Copy files"})),
});

// `paste` is not a command of the tree.
inline constexpr auto table = etcli::docs<tree>(etcli::document<"paste">({.homepage_ = "https://example.test"}));
auto main() -> int {
  return 0;
}
