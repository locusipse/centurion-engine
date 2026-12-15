// Must not compile: two documentation entries name the same command.
import std;
import etcli;
import etcli.generate;

constexpr auto tree = etcli::cmd({
    .name_        = "tool",
    .summary_     = "Documentation fixture",
    .subcommands_ = etcli::subcommands(etcli::cmd({.name_ = "copy", .summary_ = "Copy files"})),
});

// `copy` is documented twice.
inline constexpr auto table = etcli::docs<tree>(etcli::document<"copy">({.license_ = "MIT"}), etcli::document<"copy">({.homepage_ = "https://example.test"}));
auto main() -> int {
  return 0;
}
